#include "replicatedactor.hpp"

#include "actorutil.hpp"
#include "animation.hpp"
#include "npcanimation.hpp"
#include "objects.hpp"
#include "renderingmanager.hpp"
#include "vismask.hpp"

#include <components/esm3/loadarmo.hpp>
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadclot.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadgmst.hpp>
#include <components/esm3/loadligh.hpp>
#include <components/esm3/loadlock.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadprob.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/attach.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/unrefqueue.hpp>
#include <components/sceneutil/util.hpp>
#include <components/sceneutil/visitor.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwmechanics/character.hpp"
#include "../mwmechanics/weapontype.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string_view>

namespace MWRender
{
    bool playReplicatedActorAction(Animation& animation, ReplicatedActorAction action)
    {
        const std::array<std::string_view, 3> candidates = action == ReplicatedActorAction::Attack
            ? std::array<std::string_view, 3>{ "attack1", "weapononehand", "handtohand" }
            : std::array<std::string_view, 3>{ "hit1", "hit2", "hit3" };
        for (const auto group : candidates)
        {
            if (!animation.hasAnimation(group)) continue;
            const bool directional = group == "weapononehand" || group == "handtohand";
            // Stock NPC weapon groups have named attacks, not a whole-group
            // start/stop clip. The event carries no direction/strength recipe;
            // retain a cosmetic chop fallback until NPC clocks are replicated.
            const std::string_view start = directional ? "chop min attack" : "start";
            const std::string_view stop = directional ? "chop small follow stop" : "stop";
            const std::string prefix = std::string(group) + ": ";
            const float begin = animation.getTextKeyTime(prefix + std::string(start));
            if (begin < 0 || animation.getTextKeyTime(prefix + std::string(stop)) <= begin) continue;
            // Repeated reliable events must restart the clip; completed actions
            // must release their priority so idle/locomotion can resume.
            animation.disable(group);
            animation.play(group, 2, BlendMask_All, true, 1.f, start, stop, 0.f, 0, false);
            return animation.getInfo(group);
        }
        return false;
    }

    std::string_view replicatedActorAnimationGroup(ReplicatedActorLocomotion locomotion) noexcept
    {
        switch (locomotion)
        {
            case ReplicatedActorLocomotion::Idle:
                return "idle";
            case ReplicatedActorLocomotion::SneakIdle:
                return "idlesneak";
            case ReplicatedActorLocomotion::WalkForward:
                return "walkforward";
            case ReplicatedActorLocomotion::WalkBack:
                return "walkback";
            case ReplicatedActorLocomotion::WalkLeft:
                return "walkleft";
            case ReplicatedActorLocomotion::WalkRight:
                return "walkright";
            case ReplicatedActorLocomotion::RunForward:
                return "runforward";
            case ReplicatedActorLocomotion::RunBack:
                return "runback";
            case ReplicatedActorLocomotion::RunLeft:
                return "runleft";
            case ReplicatedActorLocomotion::RunRight:
                return "runright";
            case ReplicatedActorLocomotion::SneakForward:
                return "sneakforward";
            case ReplicatedActorLocomotion::SneakBack:
                return "sneakback";
            case ReplicatedActorLocomotion::SneakLeft:
                return "sneakleft";
            case ReplicatedActorLocomotion::SneakRight:
                return "sneakright";
            case ReplicatedActorLocomotion::Jump:
                return "jump";
        }
        return "idle";
    }

    namespace
    {
        class BuildFailure final : public std::runtime_error
        {
        public:
            explicit BuildFailure(ReplicatedActorResult result)
                : std::runtime_error("replicated actor appearance build failed")
                , mResult(result)
            {
            }

            ReplicatedActorResult result() const noexcept { return mResult; }

        private:
            ReplicatedActorResult mResult;
        };

        int equipmentSlot(const ESM::Clothing& clothing)
        {
            switch (clothing.mData.mType)
            {
                case ESM::Clothing::Pants:
                    return 1;
                case ESM::Clothing::Shoes:
                    return 2;
                case ESM::Clothing::Shirt:
                    return 3;
                case ESM::Clothing::Belt:
                    return 4;
                case ESM::Clothing::Robe:
                    return 5;
                case ESM::Clothing::RGlove:
                    return 6;
                case ESM::Clothing::LGlove:
                    return 7;
                case ESM::Clothing::Skirt:
                    return 8;
                case ESM::Clothing::Ring:
                    return 9;
                case ESM::Clothing::Amulet:
                    return 10;
                default:
                    throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
            }
        }

        int equipmentSlot(const ESM::Armor& armor)
        {
            switch (armor.mData.mType)
            {
                case ESM::Armor::Helmet:
                    return 11;
                case ESM::Armor::Cuirass:
                    return 12;
                case ESM::Armor::LPauldron:
                    return 13;
                case ESM::Armor::RPauldron:
                    return 14;
                case ESM::Armor::Greaves:
                    return 15;
                case ESM::Armor::Boots:
                    return 16;
                case ESM::Armor::LGauntlet:
                case ESM::Armor::LBracer:
                    return 17;
                case ESM::Armor::RGauntlet:
                case ESM::Armor::RBracer:
                    return 18;
                case ESM::Armor::Shield:
                    return 19;
                default:
                    throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
            }
        }

        int clothingPriority(const ESM::Clothing& clothing)
        {
            if (clothing.mData.mType == ESM::Clothing::Robe)
                return 24;
            if (clothing.mData.mType == ESM::Clothing::Skirt)
                return 8;
            return 2;
        }

        struct AppearancePart
        {
            int priority = 0;
            std::optional<VFS::Path::Normalized> mesh;
            bool enchantedGlow = false;
            osg::Vec4f glowColor{ 1.f, 1.f, 1.f, 1.f };
        };

        osg::Vec4f enchantmentColor(const ESM::RefId& enchantId, const MWWorld::ESMStore& store)
        {
            osg::Vec4f result(1.f, 1.f, 1.f, 1.f);
            if (enchantId.empty())
                return result;
            const ESM::Enchantment* ench = store.get<ESM::Enchantment>().search(enchantId);
            if (!ench || ench->mEffects.mList.empty())
                return result;
            const ESM::MagicEffect* effect
                = store.get<ESM::MagicEffect>().search(ench->mEffects.mList.front().mData.mEffectID);
            if (!effect)
                return result;
            result.x() = effect->mData.mRed / 255.f;
            result.y() = effect->mData.mGreen / 255.f;
            result.z() = effect->mData.mBlue / 255.f;
            return result;
        }

        std::optional<VFS::Path::Normalized> resolveShieldMesh(
            const ESM::Armor& armor, bool female, const MWWorld::ESMStore& store)
        {
            const auto& partStore = store.get<ESM::BodyPart>();
            for (const ESM::PartReference& part : armor.mParts.mParts)
            {
                if (part.mPart != ESM::PRT_Shield)
                    continue;
                const ESM::RefId* name = nullptr;
                if (female && !part.mFemale.empty())
                    name = &part.mFemale;
                else if (!part.mMale.empty())
                    name = &part.mMale;
                if (name && !name->empty())
                {
                    const ESM::BodyPart* bp = partStore.search(*name);
                    if (bp && bp->mData.mType == ESM::BodyPart::MT_Armor && !bp->mModel.empty())
                        return Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(bp->mModel));
                }
            }
            if (!armor.mModel.empty())
                return Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(armor.mModel));
            return std::nullopt;
        }

        ESM::RefId resolveShieldHitSound(const ESM::Armor& armor, const MWWorld::ESMStore& store)
        {
            const auto& gmst = store.get<ESM::GameSetting>();
            const auto* baseWeight = gmst.search("iShieldWeight");
            const auto* lightMod = gmst.search("fLightMaxMod");
            const auto* medMod = gmst.search("fMedMaxMod");
            const float refWeight = baseWeight ? float(baseWeight->mValue.getInteger()) : 15.f;
            const float lightLimit = refWeight * (lightMod ? lightMod->mValue.getFloat() : 0.6f);
            const float medLimit = refWeight * (medMod ? medMod->mValue.getFloat() : 0.9f);
            if (armor.mData.mWeight <= lightLimit)
                return ESM::RefId::stringRefId("Light Armor Hit");
            if (armor.mData.mWeight <= medLimit)
                return ESM::RefId::stringRefId("Medium Armor Hit");
            return ESM::RefId::stringRefId("Heavy Armor Hit");
        }

        class ReplicatedWeaponAnimationTime final : public SceneUtil::ControllerSource
        {
        public:
            explicit ReplicatedWeaponAnimationTime(const Animation* animation)
                : mAnimation(animation)
            {
            }

            void setGroup(std::string group, bool relative)
            {
                mGroup = std::move(group);
                mRelative = relative;
                mOrigin = 0.f;
                if (mRelative && !mGroup.empty() && mAnimation)
                {
                    const float shootStart = mAnimation->getTextKeyTime(mGroup + ": shoot start");
                    mOrigin = shootStart >= 0.f ? shootStart : mAnimation->getStartTime(mGroup);
                }
            }

            float getValue(osg::NodeVisitor*) override
            {
                if (mGroup.empty() || !mAnimation)
                    return 0.f;
                const float current = mAnimation->getCurrentTime(mGroup);
                if (current < 0.f)
                    return 0.f;
                return mRelative ? std::max(0.f, current - mOrigin) : current;
            }

        private:
            const Animation* mAnimation;
            std::string mGroup;
            bool mRelative = false;
            float mOrigin = 0.f;
        };

        class ReplicatedActorAnimation final : public Animation
        {
        public:
            ReplicatedActorAnimation(const MWWorld::Ptr& ptr, osg::ref_ptr<osg::Group> parentNode,
                Resource::ResourceSystem* resourceSystem, const MWWorld::ESMStore& store,
                std::optional<std::span<const ESM::RefId>> equipment, bool werewolf = false)
                : Animation(ptr, std::move(parentNode), resourceSystem, Context::ReplicatedActor)
                , mStaticControllerTime(std::make_shared<NullAnimationTime>())
                , mWeaponTime(std::make_shared<ReplicatedWeaponAnimationTime>(this))
            {
                if (mPtr.getType() == ESM::REC_CREA)
                {
                    const ESM::Creature* creature = mPtr.get<ESM::Creature>()->mBase;
                    if (creature == nullptr || creature->mModel.empty())
                        throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                    mBipedal = (creature->mFlags & ESM::Creature::Bipedal) != 0;
                    const VFS::Path::Normalized model
                        = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(creature->mModel));
                    const std::string skeleton
                        = Misc::ResourceHelpers::correctActorModelPath(model, mResourceSystem->getVFS());
                    requireResource(VFS::Path::Normalized(skeleton));
                    setObjectRoot(skeleton, false, false, true);
                    if (mBipedal)
                    {
                        addAnimSource(Settings::models().mXbaseanim.get(), skeleton);
                        if (equipment)
                            applyCarriedEquipment(*equipment, false, store, true);
                    }
                    addAnimSource(skeleton, skeleton);
                    bindWeaponAnimationGroup();
                    setAccumulation(osg::Vec3f(1.f, 1.f, 0.f));
                    mAnimationFallback = !hasAnimation("idle");
                    refreshWeaponVisibility();
                    if (!mAnimationFallback)
                        setLocomotion(ReplicatedActorLocomotion::Idle);
                    return;
                }

                const ESM::NPC* npc = mPtr.get<ESM::NPC>()->mBase;
                const ESM::Race* race = store.get<ESM::Race>().search(npc->mRace);
                if (race == nullptr)
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);

                const bool female = !npc->isMale();
                const bool beast = (race->mData.mFlags & ESM::Race::Beast) != 0;
                if (werewolf)
                {
                    const std::string wolfSkeleton = Misc::ResourceHelpers::correctActorModelPath(
                        VFS::Path::toNormalized(getActorSkeleton(false, female, beast, true)),
                        mResourceSystem->getVFS());
                    if (mResourceSystem->getVFS()->exists(VFS::Path::Normalized(wolfSkeleton)))
                        mWerewolf = true;
                }
                const std::string defaultSkeleton = Misc::ResourceHelpers::correctActorModelPath(
                    VFS::Path::toNormalized(getActorSkeleton(false, female, beast, mWerewolf)),
                    mResourceSystem->getVFS());
                std::string skeleton = defaultSkeleton;
                bool customModel = false;
                if (!mWerewolf && !npc->mModel.empty())
                {
                    const VFS::Path::Normalized model
                        = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(npc->mModel));
                    customModel = !isDefaultActorSkeleton(model);
                    skeleton = Misc::ResourceHelpers::correctActorModelPath(model, mResourceSystem->getVFS());
                }
                requireResource(VFS::Path::Normalized(skeleton));

                std::array<AppearancePart, ESM::PRT_Count> parts;
                const ESM::RefId raceId = mWerewolf ? ESM::RefId::stringRefId("werewolf") : npc->mRace;
                const auto& bodyParts = NpcAnimation::getBodyParts(raceId, female, false, mWerewolf);
                for (std::size_t index = ESM::PRT_Neck; index < ESM::PRT_Count; ++index)
                {
                    if (bodyParts[index] != nullptr)
                        assign(parts, static_cast<ESM::PartReferenceType>(index), 1, bodyParts[index]);
                }
                if (mWerewolf)
                {
                    if (const ESM::BodyPart* head = store.get<ESM::BodyPart>().search(ESM::RefId::stringRefId("WerewolfHead")))
                        assign(parts, ESM::PRT_Head, 1, head);
                    if (const ESM::BodyPart* hair = store.get<ESM::BodyPart>().search(ESM::RefId::stringRefId("WerewolfHair")))
                        assign(parts, ESM::PRT_Hair, 1, hair);
                }
                else
                {
                    assignNamed(parts, ESM::PRT_Head, 1, npc->mHead, store);
                    assignNamed(parts, ESM::PRT_Hair, 1, npc->mHair, store);
                    if (equipment)
                        applyEquipment(parts, *equipment, female, store);
                    else
                        applyEquipment(parts, *npc, female, store);
                }

                for (const AppearancePart& part : parts)
                    if (part.mesh)
                        requireResource(*part.mesh);

                setObjectRoot(skeleton, true, true, false);
                for (std::size_t index = 0; index < parts.size(); ++index)
                    if (parts[index].mesh)
                        attachPart(static_cast<ESM::PartReferenceType>(index), *parts[index].mesh, {},
                            parts[index].enchantedGlow, &parts[index].glowColor);
                if (!mWerewolf && equipment)
                    applyCarriedEquipment(*equipment, female, store, false);

                if (!mWerewolf)
                {
                    const std::string_view base = Settings::models().mXbaseanim.get().value();
                    if (!base.empty())
                        addAnimSource(base, skeleton);
                    if (defaultSkeleton != base)
                        addAnimSource(defaultSkeleton, skeleton);
                    if (customModel)
                        addAnimSource(skeleton, skeleton);
                    if (beast && npc->mRace.contains("argonian"))
                        addAnimSource(Settings::models().mXargonianswimkna.get().value(), skeleton);
                }
                else
                {
                    addAnimSource(defaultSkeleton, skeleton);
                }

                bindWeaponAnimationGroup();

                // Canonical snapshots own horizontal root motion. Reset the animation root each frame.
                setAccumulation(osg::Vec3f(1.f, 1.f, 0.f));
                mAnimationFallback = !hasAnimation("idle");
                refreshWeaponVisibility();
                if (!mAnimationFallback)
                    setLocomotion(ReplicatedActorLocomotion::Idle);
            }

            ~ReplicatedActorAnimation() override { setArrowVisible(false); }

            bool animationFallback() const noexcept { return mAnimationFallback; }

            osg::Vec3f runAnimation(float duration) override
            {
                osg::Vec3f movement = Animation::runAnimation(duration);
                if (!mTransitionGroup.empty())
                {
                    if (!getInfo(mTransitionGroup))
                    {
                        mTransitionGroup.clear();
                        mWeaponAttachPending = false;
                        mWeaponDetachPending = false;
                        refreshWeaponVisibility();
                    }
                    else
                    {
                        const float cur = getCurrentTime(mTransitionGroup);
                        bool changed = false;
                        if (mWeaponAttachPending && cur >= mWeaponAttachTime)
                        {
                            mWeaponAttachPending = false;
                            changed = true;
                        }
                        if (mWeaponDetachPending && cur >= mWeaponDetachTime)
                        {
                            mWeaponDetachPending = false;
                            changed = true;
                        }
                        if (changed)
                            refreshWeaponVisibility();
                    }
                }
                if (mEquippedWeaponType == ESM::Weapon::MarksmanThrown
                    || mEquippedWeaponType == ESM::Weapon::MarksmanBow
                    || mEquippedWeaponType == ESM::Weapon::MarksmanCrossbow)
                    refreshWeaponVisibility();
                return movement;
            }

            void refreshWeaponVisibility()
            {
                if (hasCommittedMelee() || hasCommittedCast() || committedChargeState() != 0)
                {
                    if (!mTransitionGroup.empty())
                    {
                        disable(mTransitionGroup);
                        mTransitionGroup.clear();
                    }
                    mWeaponAttachPending = false;
                    mWeaponDetachPending = false;
                }
                bool showWeapon = !mDead
                    && ((mDrawState == 1 && !mWeaponAttachPending) || mWeaponDetachPending
                        || hasCommittedMelee() || committedChargeState() != 0);
                if (showWeapon && mEquippedWeaponType == ESM::Weapon::MarksmanThrown && committedMeleePhase() == 3)
                {
                    const float attachTime = getTextKeyTime("throwweapon: shoot follow attach");
                    const float cur = getCurrentTime("throwweapon");
                    if (cur >= 0.f && (attachTime < 0.f || cur < attachTime))
                        showWeapon = false;
                }
                if (mWeaponNode)
                    mWeaponNode->setNodeMask(showWeapon ? mWeaponNodeMask : 0u);
                bool wantArrow = false;
                if (!mDead && showWeapon && mWeaponNode && !mEquippedAmmoModel.empty())
                {
                    if (mEquippedWeaponType == ESM::Weapon::MarksmanBow && mEquippedAmmoType == ESM::Weapon::Arrow)
                    {
                        const unsigned meleePhase = committedMeleePhase();
                        wantArrow = (meleePhase == 1 || meleePhase == 2 || committedChargeState() == 4);
                    }
                    else if (mEquippedWeaponType == ESM::Weapon::MarksmanCrossbow && mEquippedAmmoType == ESM::Weapon::Bolt)
                    {
                        wantArrow = true;
                        if (committedMeleePhase() == 3)
                        {
                            const float attachTime = getTextKeyTime("crossbow: shoot follow attach");
                            const float cur = getCurrentTime("crossbow");
                            if (cur >= 0.f && (attachTime < 0.f || cur < attachTime))
                                wantArrow = false;
                        }
                    }
                }
                setArrowVisible(wantArrow);
                const bool twoHanded = (MWMechanics::getWeaponType(activeWeaponType())->mFlags
                    & ESM::WeaponType::TwoHanded) != 0;
                const bool showLeft = !mDead && !twoHanded;
                if (mCarriedLeftNode)
                    mCarriedLeftNode->setNodeMask(showLeft ? mCarriedLeftNodeMask : 0u);
                if (mHasTorch && showLeft && !mAnimationFallback && hasAnimation("torch"))
                {
                    if (!getInfo("torch"))
                        play("torch", MWMechanics::Priority_Torch, BlendMask_LeftArm, false, 1.f,
                            "start", "stop", 0.f, std::numeric_limits<std::uint32_t>::max(), true);
                }
                else
                {
                    disable("torch");
                }
            }

            bool setDrawState(unsigned drawState)
            {
                if (drawState > 2)
                    return false;
                if (!mHasInitialDrawState)
                {
                    mHasInitialDrawState = true;
                    const bool changed = mDrawState != drawState;
                    mDrawState = drawState;
                    refreshWeaponVisibility();
                    if (changed && !mAnimationFallback && !mDead && mLocomotion)
                        applyLocomotion(*mLocomotion, true);
                    return true;
                }
                if (mDrawState == drawState)
                {
                    refreshWeaponVisibility();
                    return true;
                }
                const int prevType = activeWeaponType();
                mDrawState = drawState;
                const int nextType = activeWeaponType();
                if (!mDead && !mAnimationFallback && !hasCommittedMelee() && !hasCommittedCast()
                    && committedChargeState() == 0)
                {
                    if (!mTransitionGroup.empty())
                    {
                        disable(mTransitionGroup);
                        mTransitionGroup.clear();
                    }
                    mWeaponAttachPending = false;
                    mWeaponDetachPending = false;
                    const bool useShieldAnims = mCarriedLeftNode && !mHasTorch && hasAnimation("shield");
                    auto sndMgr = MWBase::Environment::get().getSoundManager();
                    AnimPriority priority(MWMechanics::Priority_Weapon);
                    if (mBipedal)
                        priority[BoneGroup_LowerBody] = MWMechanics::Priority_WeaponLowerBody;
                    if (nextType == ESM::Weapon::None && prevType != ESM::Weapon::None)
                    {
                        const std::string prevGroup = resolveWeaponGroup(prevType);
                        int mask = BlendMask_All;
                        if (useShieldAnims && prevType != ESM::Weapon::Spell
                            && getTextKeyTime("shield: unequip start") >= 0.f
                            && getTextKeyTime("shield: unequip stop") > getTextKeyTime("shield: unequip start"))
                        {
                            mask &= ~BlendMask_LeftArm;
                            disable("shield");
                            play("shield", MWMechanics::Priority_Block, BlendMask_LeftArm, true, 1.f,
                                "unequip start", "unequip stop", 0.f, 0, false);
                        }
                        if (!prevGroup.empty()
                            && getTextKeyTime(prevGroup + ": unequip start") >= 0.f
                            && getTextKeyTime(prevGroup + ": unequip stop") > getTextKeyTime(prevGroup + ": unequip start"))
                        {
                            disable(prevGroup);
                            play(prevGroup, priority, mask, true, 1.f, "unequip start", "unequip stop", 0.f, 0, false);
                            if (getInfo(prevGroup))
                            {
                                mTransitionGroup = prevGroup;
                                const float detach = getTextKeyTime(prevGroup + ": unequip detach");
                                if (prevType != ESM::Weapon::Spell && mWeaponNode && detach >= 0.f)
                                {
                                    mWeaponDetachTime = detach;
                                    mWeaponDetachPending = true;
                                }
                            }
                        }
                        if (isRealWeapon(prevType) && sndMgr)
                        {
                            const ESM::RefId& downSound = MWMechanics::getWeaponType(prevType)->mSoundIdDown;
                            if (!downSound.empty())
                                sndMgr->playSound3D(mPtr, downSound, 1.f, 1.f);
                        }
                    }
                    else if (nextType != ESM::Weapon::None)
                    {
                        const std::string nextGroup = resolveWeaponGroup(nextType);
                        int mask = BlendMask_All;
                        if (useShieldAnims && nextType != ESM::Weapon::Spell
                            && getTextKeyTime("shield: equip start") >= 0.f
                            && getTextKeyTime("shield: equip stop") > getTextKeyTime("shield: equip start"))
                        {
                            mask &= ~BlendMask_LeftArm;
                            disable("shield");
                            play("shield", MWMechanics::Priority_Block, BlendMask_LeftArm, true, 1.f,
                                "equip start", "equip stop", 0.f, 0, false);
                        }
                        if (!nextGroup.empty()
                            && getTextKeyTime(nextGroup + ": equip start") >= 0.f
                            && getTextKeyTime(nextGroup + ": equip stop") > getTextKeyTime(nextGroup + ": equip start"))
                        {
                            disable(nextGroup);
                            play(nextGroup, priority, mask, true, 1.f, "equip start", "equip stop", 0.f, 0, false);
                            if (getInfo(nextGroup))
                            {
                                mTransitionGroup = nextGroup;
                                const float attach = getTextKeyTime(nextGroup + ": equip attach");
                                if (nextType != ESM::Weapon::Spell && mWeaponNode && attach >= 0.f)
                                {
                                    mWeaponAttachTime = attach;
                                    mWeaponAttachPending = true;
                                }
                            }
                        }
                        if (isRealWeapon(nextType) && sndMgr)
                        {
                            const ESM::RefId& upSound = MWMechanics::getWeaponType(nextType)->mSoundIdUp;
                            if (!upSound.empty())
                                sndMgr->playSound3D(mPtr, upSound, 1.f, 1.f);
                        }
                    }
                }
                refreshWeaponVisibility();
                if (!mAnimationFallback && !mDead && mLocomotion)
                    applyLocomotion(*mLocomotion, true);
                return true;
            }

            void setSwimming(bool swimming)
            {
                if (mSwimming == swimming)
                    return;
                mSwimming = swimming;
                if (mSwimming && !mAmbientIdleGroup.empty())
                {
                    disable(mAmbientIdleGroup);
                    mAmbientIdleGroup.clear();
                }
                if (!mAnimationFallback && !mDead && mLocomotion)
                    applyLocomotion(*mLocomotion, true);
            }

            void setAmbientAi(std::uint8_t idleAnim, bool headTracking, float headYaw, float headPitch)
            {
                if (mDead)
                {
                    setHeadYaw(0.f);
                    setHeadPitch(0.f);
                    if (!mAmbientIdleGroup.empty())
                    {
                        disable(mAmbientIdleGroup);
                        mAmbientIdleGroup.clear();
                    }
                    mAmbientIdle = 0;
                    return;
                }
                if (headTracking && std::isfinite(headYaw) && std::isfinite(headPitch))
                {
                    setHeadYaw(std::clamp(headYaw, -1.2f, 1.2f));
                    setHeadPitch(std::clamp(headPitch, -0.7f, 0.7f));
                }
                else
                {
                    setHeadYaw(0.f);
                    setHeadPitch(0.f);
                }
                if (idleAnim == mAmbientIdle)
                    return;
                mAmbientIdle = idleAnim;
                if (!mAmbientIdleGroup.empty())
                {
                    disable(mAmbientIdleGroup);
                    mAmbientIdleGroup.clear();
                }
                if (mAnimationFallback || mSwimming || idleAnim < 2 || idleAnim > 9
                    || (mLocomotion && *mLocomotion != ReplicatedActorLocomotion::Idle)
                    || activeWeaponType() != ESM::Weapon::None)
                    return;
                const std::string group = "idle" + std::to_string(idleAnim);
                if (hasAnimation(group))
                {
                    play(group, MWMechanics::Priority_WeaponLowerBody, BlendMask_All, true, 1.f, "start", "stop", 0.f,
                        0, false);
                    if (getInfo(group))
                        mAmbientIdleGroup = group;
                }
            }

            bool playBlock()
            {
                if (mAnimationFallback || mDead)
                    return false;
                if (hasAnimation("shield") && getTextKeyTime("shield: block start") >= 0.f
                    && getTextKeyTime("shield: block stop") > getTextKeyTime("shield: block start"))
                {
                    disable("shield");
                    play("shield", MWMechanics::Priority_Block, BlendMask_LeftArm, true, 1.f,
                        "block start", "block stop", 0.f, 0, false);
                }
                if (auto sndMgr = MWBase::Environment::get().getSoundManager())
                {
                    const ESM::RefId soundId = mShieldHitSoundId.empty()
                        ? ESM::RefId::stringRefId("Light Armor Hit") : mShieldHitSoundId;
                    sndMgr->playSound3D(mPtr, soundId, 1.f, 1.f);
                }
                return true;
            }

            void setLocomotion(ReplicatedActorLocomotion locomotion)
            {
                if (mAnimationFallback || mDead || (mLocomotion && *mLocomotion == locomotion))
                    return;
                applyLocomotion(locomotion, false);
            }

            void preserveLocomotionFrom(const ReplicatedActorAnimation& source)
            {
                mDrawState = source.mDrawState;
                mHasInitialDrawState = true;
                mSwimming = source.mSwimming;
                refreshWeaponVisibility();
                if (!source.mLocomotion || source.mDead) return;
                applyLocomotion(*source.mLocomotion, true);
                if (mAnimationFallback) return;
                if (!mCurrentIdle.empty() && mCurrentIdle == source.mCurrentIdle)
                {
                    float completion = 0.f, speed = 1.f;
                    uint32_t loops = 0;
                    if (source.getInfo(source.mCurrentIdle, &completion, &speed, &loops))
                    {
                        disable(mCurrentIdle);
                        play(mCurrentIdle, mCurrentIdlePriority, BlendMask_All, false, speed, "start", "stop",
                            completion, loops, true);
                    }
                }
                if (!mCurrentMovement.empty() && mCurrentMovement == source.mCurrentMovement)
                {
                    float completion = 0.f, speed = 1.f;
                    uint32_t loops = 0;
                    if (source.getInfo(source.mCurrentMovement, &completion, &speed, &loops))
                    {
                        disable(mCurrentMovement);
                        play(mCurrentMovement, mCurrentMovementPriority, mCurrentMovementMask, false, speed,
                            "start", "stop", completion, loops, true);
                    }
                }
            }

            void setDead(bool dead)
            {
                if (mAnimationFallback || mDead == dead)
                    return;
                if (!mCurrentIdle.empty())
                    disable(mCurrentIdle);
                if (!mCurrentMovement.empty())
                    disable(mCurrentMovement);
                if (!mAmbientIdleGroup.empty())
                    disable(mAmbientIdleGroup);
                mCurrentIdle.clear();
                mCurrentMovement.clear();
                mAmbientIdleGroup.clear();
                mAmbientIdle = 0;
                setHeadYaw(0.f);
                setHeadPitch(0.f);
                mLocomotion.reset();
                mDead = dead;
                refreshWeaponVisibility();
                if (dead && hasAnimation("death1"))
                {
                    play("death1", MWMechanics::Priority_Death, BlendMask_All, false, 1.f, "start", "stop", 0.f, 0, false);
                    mCurrentIdle = "death1";
                    mCurrentIdlePriority = MWMechanics::Priority_Death;
                }
                else if (!dead)
                    setLocomotion(ReplicatedActorLocomotion::Idle);
            }

            bool setCast(bool active, unsigned range, float completion)
            {
                if (range > 2 || !std::isfinite(completion) || completion < 0.f || completion >= 1.f)
                    return false;
                disable("spellcast");
                if (!active || mDead) return true;
                if (mAnimationFallback || !hasAnimation("spellcast")) return false;
                const std::array<std::string, 3> names{"self", "touch", "target"};
                AnimPriority priority(MWMechanics::Priority_Weapon);
                if (mBipedal)
                    priority[BoneGroup_LowerBody] = MWMechanics::Priority_WeaponLowerBody;
                play("spellcast", priority, BlendMask_All, true, 1.f, names[range] + " start", names[range] + " stop",
                    completion, 0, false);
                return true;
            }

            bool playAction(ReplicatedActorAction action)
            {
                if (mAnimationFallback || mDead)
                    return false;
                return playReplicatedActorAction(*this, action);
            }

        private:
            void bindWeaponAnimationGroup()
            {
                if (!mWeaponNode)
                    return;
                const ESM::WeaponType* weapInfo = MWMechanics::getWeaponType(mEquippedWeaponType);
                std::string group(weapInfo->mLongGroup);
                if (!group.empty() && !hasAnimation(group))
                {
                    if ((weapInfo->mFlags & ESM::WeaponType::TwoHanded)
                        && weapInfo->mWeaponClass == ESM::WeaponType::Melee)
                        group = MWMechanics::getWeaponType(ESM::Weapon::LongBladeTwoHand)->mLongGroup;
                    else
                        group = MWMechanics::getWeaponType(ESM::Weapon::LongBladeOneHand)->mLongGroup;
                }
                mWeaponTime->setGroup(std::move(group), weapInfo->mWeaponClass == ESM::WeaponType::Ranged);
            }

            std::string resolveWeaponGroup(int weaponType) const
            {
                if (weaponType == ESM::Weapon::None)
                    return {};
                if (weaponType == ESM::Weapon::Spell)
                    return (mBipedal && hasAnimation("spellcast")) ? std::string("spellcast") : std::string{};
                const ESM::WeaponType* weapInfo = MWMechanics::getWeaponType(weaponType);
                std::string group(weapInfo->mLongGroup);
                if (!group.empty() && !hasAnimation(group))
                {
                    if ((weapInfo->mFlags & ESM::WeaponType::TwoHanded)
                        && weapInfo->mWeaponClass == ESM::WeaponType::Melee)
                        group = MWMechanics::getWeaponType(ESM::Weapon::LongBladeTwoHand)->mLongGroup;
                    else
                        group = MWMechanics::getWeaponType(ESM::Weapon::LongBladeOneHand)->mLongGroup;
                }
                return hasAnimation(group) ? group : std::string{};
            }

            osg::Group* findArrowBone() const
            {
                if (!mWeaponNode || mEquippedAmmoModel.empty())
                    return nullptr;
                const int expectedAmmo = MWMechanics::getWeaponType(mEquippedWeaponType)->mAmmoType;
                if (expectedAmmo == ESM::Weapon::None || expectedAmmo != mEquippedAmmoType)
                    return nullptr;
                const std::string& attachBone = MWMechanics::getWeaponType(mEquippedAmmoType)->mAttachBone;
                const NodeMap& nodes = getNodeMap();
                if (const auto found = nodes.find(attachBone); found != nodes.end() && found->second)
                    return found->second->asGroup();
                SceneUtil::FindByNameVisitor findVisitor("ArrowBone");
                mWeaponNode->accept(findVisitor);
                return findVisitor.mFoundNode;
            }

            void setArrowVisible(bool visible)
            {
                if (!visible)
                {
                    if (mArrowNode && mArrowParent)
                        mArrowParent->removeChild(mArrowNode);
                    mArrowNode = nullptr;
                    mArrowParent = nullptr;
                    return;
                }
                if (mArrowNode || mEquippedAmmoModel.empty())
                    return;
                osg::Group* parent = findArrowBone();
                if (!parent || !mResourceSystem->getVFS()->exists(mEquippedAmmoModel))
                    return;
                osg::ref_ptr<osg::Node> arrow
                    = mResourceSystem->getSceneManager()->getInstance(mEquippedAmmoModel, parent);
                if (!arrow)
                    return;
                if (mEquippedAmmoEnchantGlow)
                    SceneUtil::addEnchantedGlow(arrow, mResourceSystem, mEquippedAmmoGlowColor);
                mArrowParent = parent;
                mArrowNode = std::move(arrow);
            }

            int activeWeaponType() const noexcept
            {
                if (mDrawState == 2)
                    return ESM::Weapon::Spell;
                if (mDrawState == 1)
                    return mEquippedWeaponType;
                return ESM::Weapon::None;
            }

            static bool isRealWeapon(int weaponType) noexcept
            {
                return weaponType != ESM::Weapon::None && weaponType != ESM::Weapon::HandToHand
                    && weaponType != ESM::Weapon::Spell;
            }

            std::string_view weaponShortGroup(int weaponType) const noexcept
            {
                if (!mBipedal && !isRealWeapon(weaponType))
                    return {};
                if (weaponType == ESM::Weapon::HandToHand && !mBipedal)
                    return {};
                return MWMechanics::getWeaponType(weaponType)->mShortGroup;
            }

            std::string fallbackShortWeaponGroup(
                int weaponType, const std::string& baseGroupName, BlendMask* blendMask = nullptr) const
            {
                if (!isRealWeapon(weaponType))
                {
                    if (blendMask != nullptr)
                        *blendMask = BlendMask_LowerBody;
                    return baseGroupName;
                }
                static const std::string_view oneHandFallback
                    = MWMechanics::getWeaponType(ESM::Weapon::LongBladeOneHand)->mShortGroup;
                static const std::string_view twoHandFallback
                    = MWMechanics::getWeaponType(ESM::Weapon::LongBladeTwoHand)->mShortGroup;
                const ESM::WeaponType* weapInfo = MWMechanics::getWeaponType(weaponType);
                std::string groupName = baseGroupName;
                if ((weapInfo->mFlags & ESM::WeaponType::TwoHanded)
                    && weapInfo->mWeaponClass == ESM::WeaponType::Melee)
                    groupName += twoHandFallback;
                else
                    groupName += oneHandFallback;
                if (weaponType == ESM::Weapon::MarksmanCrossbow && blendMask != nullptr)
                    *blendMask = BlendMask_LowerBody;
                if (!hasAnimation(groupName))
                {
                    groupName = baseGroupName;
                    if (blendMask != nullptr)
                        *blendMask = BlendMask_LowerBody;
                }
                return groupName;
            }

            std::string resolveIdleGroup(ReplicatedActorLocomotion locomotion, int& outPriority) const
            {
                if (mSwimming && hasAnimation("idleswim"))
                {
                    outPriority = MWMechanics::Priority_Default;
                    return "idleswim";
                }
                if (locomotion == ReplicatedActorLocomotion::SneakIdle && hasAnimation("idlesneak"))
                {
                    outPriority = MWMechanics::Priority_SneakIdleLowerBody;
                    return "idlesneak";
                }
                outPriority = MWMechanics::Priority_Default;
                const int weaponType = activeWeaponType();
                std::string group = "idle";
                const std::string_view suffix = weaponShortGroup(weaponType);
                if (!suffix.empty())
                {
                    std::string suffixed = group + std::string(suffix);
                    if (hasAnimation(suffixed))
                        group = std::move(suffixed);
                    else
                        group = fallbackShortWeaponGroup(weaponType, group);
                }
                if (!hasAnimation(group))
                    group = "idle";
                return hasAnimation(group) ? group : std::string{};
            }

            std::string resolveMovementGroup(ReplicatedActorLocomotion locomotion, int& outPriority, BlendMask& outMask) const
            {
                outMask = BlendMask_All;
                if (locomotion == ReplicatedActorLocomotion::Idle || locomotion == ReplicatedActorLocomotion::SneakIdle)
                {
                    outPriority = MWMechanics::Priority_Default;
                    return {};
                }
                if (locomotion == ReplicatedActorLocomotion::Jump)
                {
                    if (mSwimming)
                    {
                        outPriority = MWMechanics::Priority_Default;
                        return {};
                    }
                    outPriority = MWMechanics::Priority_Jump;
                    return hasAnimation("jump") ? std::string("jump") : std::string{};
                }
                outPriority = MWMechanics::Priority_Movement;
                std::array<std::string_view, 4> bases{};
                if (mSwimming)
                {
                    switch (locomotion)
                    {
                        case ReplicatedActorLocomotion::WalkForward:
                            bases = { "swimwalkforward", "walkforward", {}, {} };
                            break;
                        case ReplicatedActorLocomotion::WalkBack:
                            bases = { "swimwalkback", "walkback", {}, {} };
                            break;
                        case ReplicatedActorLocomotion::WalkLeft:
                            bases = { "swimwalkleft", "walkleft", {}, {} };
                            break;
                        case ReplicatedActorLocomotion::WalkRight:
                            bases = { "swimwalkright", "walkright", {}, {} };
                            break;
                        case ReplicatedActorLocomotion::RunForward:
                        case ReplicatedActorLocomotion::SneakForward:
                            bases = { "swimrunforward", "swimwalkforward", "runforward", "walkforward" };
                            break;
                        case ReplicatedActorLocomotion::RunBack:
                        case ReplicatedActorLocomotion::SneakBack:
                            bases = { "swimrunback", "swimwalkback", "runback", "walkback" };
                            break;
                        case ReplicatedActorLocomotion::RunLeft:
                        case ReplicatedActorLocomotion::SneakLeft:
                            bases = { "swimrunleft", "swimwalkleft", "runleft", "walkleft" };
                            break;
                        case ReplicatedActorLocomotion::RunRight:
                        case ReplicatedActorLocomotion::SneakRight:
                            bases = { "swimrunright", "swimwalkright", "runright", "walkright" };
                            break;
                        default:
                            break;
                    }
                }
                else
                {
                    bases[0] = replicatedActorAnimationGroup(locomotion);
                    switch (locomotion)
                    {
                        case ReplicatedActorLocomotion::RunForward:
                        case ReplicatedActorLocomotion::SneakForward:
                            bases[1] = "walkforward";
                            break;
                        case ReplicatedActorLocomotion::RunBack:
                        case ReplicatedActorLocomotion::SneakBack:
                            bases[1] = "walkback";
                            break;
                        case ReplicatedActorLocomotion::RunLeft:
                        case ReplicatedActorLocomotion::SneakLeft:
                            bases[1] = "walkleft";
                            break;
                        case ReplicatedActorLocomotion::RunRight:
                        case ReplicatedActorLocomotion::SneakRight:
                            bases[1] = "walkright";
                            break;
                        default:
                            break;
                    }
                }
                const int weaponType = activeWeaponType();
                const std::string_view suffix = weaponShortGroup(weaponType);
                for (std::string_view base : bases)
                {
                    if (base.empty())
                        continue;
                    BlendMask mask = BlendMask_All;
                    std::string group(base);
                    if (!suffix.empty())
                    {
                        std::string suffixed = group + std::string(suffix);
                        if (hasAnimation(suffixed))
                            group = std::move(suffixed);
                        else
                            group = fallbackShortWeaponGroup(weaponType, group, &mask);
                    }
                    if (hasAnimation(group))
                    {
                        outMask = mask;
                        return group;
                    }
                }
                return {};
            }

            void applyLocomotion(ReplicatedActorLocomotion locomotion, bool force)
            {
                int idlePriority = MWMechanics::Priority_Default;
                const std::string idleGroup = resolveIdleGroup(locomotion, idlePriority);
                if (!idleGroup.empty()
                    && (force || mCurrentIdle != idleGroup || mCurrentIdlePriority != idlePriority))
                {
                    float startPoint = 0.f;
                    if (mCurrentIdle == idleGroup)
                        getInfo(mCurrentIdle, &startPoint);
                    if (!mCurrentIdle.empty())
                        disable(mCurrentIdle);
                    play(idleGroup, idlePriority, BlendMask_All, false, 1.f, "start", "stop", startPoint,
                        std::numeric_limits<std::uint32_t>::max(), true);
                    mCurrentIdle = idleGroup;
                    mCurrentIdlePriority = idlePriority;
                }

                int movePriority = MWMechanics::Priority_Movement;
                BlendMask moveMask = BlendMask_All;
                const std::string moveGroup = resolveMovementGroup(locomotion, movePriority, moveMask);
                if (moveGroup.empty())
                {
                    if (!mCurrentMovement.empty())
                    {
                        disable(mCurrentMovement);
                        mCurrentMovement.clear();
                    }
                }
                else if (force || mCurrentMovement != moveGroup || mCurrentMovementMask != moveMask
                    || mCurrentMovementPriority != movePriority)
                {
                    float startPoint = 0.f;
                    if (mCurrentMovement == moveGroup)
                        getInfo(mCurrentMovement, &startPoint);
                    if (!mCurrentMovement.empty())
                        disable(mCurrentMovement);
                    play(moveGroup, movePriority, moveMask, false, 1.f, "start", "stop", startPoint,
                        std::numeric_limits<std::uint32_t>::max(), true);
                    mCurrentMovement = moveGroup;
                    mCurrentMovementMask = moveMask;
                    mCurrentMovementPriority = movePriority;
                }
                if ((locomotion != ReplicatedActorLocomotion::Idle || mSwimming
                        || activeWeaponType() != ESM::Weapon::None)
                    && !mAmbientIdleGroup.empty())
                {
                    disable(mAmbientIdleGroup);
                    mAmbientIdleGroup.clear();
                }
                mLocomotion = locomotion;
            }
            void requireResource(VFS::Path::NormalizedView mesh) const
            {
                if (!mResourceSystem->getVFS()->exists(mesh))
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
            }

            static void assign(std::array<AppearancePart, ESM::PRT_Count>& parts, ESM::PartReferenceType type,
                int priority, const ESM::BodyPart* bodyPart, bool enchantedGlow = false,
                const osg::Vec4f& glowColor = osg::Vec4f(1.f, 1.f, 1.f, 1.f))
            {
                if (static_cast<std::size_t>(type) >= parts.size())
                    throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                if (priority <= parts[type].priority)
                    return;
                parts[type].priority = priority;
                parts[type].mesh.reset();
                parts[type].enchantedGlow = enchantedGlow;
                parts[type].glowColor = glowColor;
                if (bodyPart != nullptr)
                {
                    if (bodyPart->mModel.empty())
                        throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                    parts[type].mesh = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(bodyPart->mModel));
                }
            }

            static void assignNamed(std::array<AppearancePart, ESM::PRT_Count>& parts, ESM::PartReferenceType type,
                int priority, const ESM::RefId& id, const MWWorld::ESMStore& store)
            {
                if (id.empty())
                    return;
                const ESM::BodyPart* bodyPart = store.get<ESM::BodyPart>().search(id);
                if (bodyPart == nullptr)
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                assign(parts, type, priority, bodyPart);
            }

            static void reserve(
                std::array<AppearancePart, ESM::PRT_Count>& parts, ESM::PartReferenceType type, int priority)
            {
                assign(parts, type, priority, nullptr);
            }

            static void applyPartReferences(std::array<AppearancePart, ESM::PRT_Count>& parts,
                const std::vector<ESM::PartReference>& references, bool female, int priority,
                const MWWorld::ESMStore& store, bool enchantedGlow = false,
                const osg::Vec4f& glowColor = osg::Vec4f(1.f, 1.f, 1.f, 1.f))
            {
                for (const ESM::PartReference& reference : references)
                {
                    if (reference.mPart >= ESM::PRT_Count)
                        throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                    const ESM::RefId& id = female && !reference.mFemale.empty() ? reference.mFemale : reference.mMale;
                    if (id.empty())
                    {
                        reserve(parts, static_cast<ESM::PartReferenceType>(reference.mPart), priority);
                        continue;
                    }
                    const ESM::BodyPart* bodyPart = store.get<ESM::BodyPart>().search(id);
                    if (bodyPart == nullptr)
                        throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                    assign(parts, static_cast<ESM::PartReferenceType>(reference.mPart), priority, bodyPart,
                        enchantedGlow, glowColor);
                }
            }

            static void applyEquipment(std::array<AppearancePart, ESM::PRT_Count>& parts, const ESM::NPC& npc,
                bool female, const MWWorld::ESMStore& store)
            {
                std::set<int> occupiedSlots;
                for (const ESM::ContItem& item : npc.mInventory.mList)
                {
                    if (item.mCount <= 0)
                        continue;
                    const int type = store.find(item.mItem);
                    if (type == 0)
                        throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                    if (type == ESM::Clothing::sRecordId)
                    {
                        const ESM::Clothing* clothing = store.get<ESM::Clothing>().search(item.mItem);
                        if (clothing == nullptr)
                            throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                        if (!occupiedSlots.insert(equipmentSlot(*clothing)).second)
                            continue;
                        const int priority = clothingPriority(*clothing);
                        const bool glow = !clothing->mEnchant.empty();
                        const osg::Vec4f color = glow ? enchantmentColor(clothing->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                        applyPartReferences(parts, clothing->mParts.mParts, female, priority, store, glow, color);
                        if (clothing->mData.mType == ESM::Clothing::Robe)
                        {
                            constexpr ESM::PartReferenceType covered[] = { ESM::PRT_Groin, ESM::PRT_Skirt,
                                ESM::PRT_RLeg, ESM::PRT_LLeg, ESM::PRT_RUpperarm, ESM::PRT_LUpperarm, ESM::PRT_RKnee,
                                ESM::PRT_LKnee, ESM::PRT_RForearm, ESM::PRT_LForearm, ESM::PRT_Cuirass };
                            for (const auto part : covered)
                                reserve(parts, part, priority);
                        }
                        else if (clothing->mData.mType == ESM::Clothing::Skirt)
                        {
                            reserve(parts, ESM::PRT_Groin, priority);
                            reserve(parts, ESM::PRT_RLeg, priority);
                            reserve(parts, ESM::PRT_LLeg, priority);
                        }
                    }
                    else if (type == ESM::Armor::sRecordId)
                    {
                        const ESM::Armor* armor = store.get<ESM::Armor>().search(item.mItem);
                        if (armor == nullptr)
                            throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                        if (!occupiedSlots.insert(equipmentSlot(*armor)).second)
                            continue;
                        const bool glow = !armor->mEnchant.empty();
                        const osg::Vec4f color = glow ? enchantmentColor(armor->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                        applyPartReferences(parts, armor->mParts.mParts, female, 3, store, glow, color);
                        if (armor->mData.mType == ESM::Armor::Helmet)
                            reserve(parts, ESM::PRT_Hair, 3);
                    }
                }
            }

            static void applyEquipment(std::array<AppearancePart, ESM::PRT_Count>& parts,
                std::span<const ESM::RefId> equipment, bool female, const MWWorld::ESMStore& store)
            {
                for (const ESM::RefId& id : equipment)
                {
                    if (id.empty())
                        continue;
                    const int type = store.find(id);
                    if (type == ESM::Clothing::sRecordId)
                    {
                        const ESM::Clothing* clothing = store.get<ESM::Clothing>().search(id);
                        if (!clothing)
                            throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                        const int priority = clothingPriority(*clothing);
                        const bool glow = !clothing->mEnchant.empty();
                        const osg::Vec4f color = glow ? enchantmentColor(clothing->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                        applyPartReferences(parts, clothing->mParts.mParts, female, priority, store, glow, color);
                        if (clothing->mData.mType == ESM::Clothing::Robe)
                        {
                            constexpr ESM::PartReferenceType covered[] = { ESM::PRT_Groin, ESM::PRT_Skirt,
                                ESM::PRT_RLeg, ESM::PRT_LLeg, ESM::PRT_RUpperarm, ESM::PRT_LUpperarm, ESM::PRT_RKnee,
                                ESM::PRT_LKnee, ESM::PRT_RForearm, ESM::PRT_LForearm, ESM::PRT_Cuirass };
                            for (const auto part : covered)
                                reserve(parts, part, priority);
                        }
                        else if (clothing->mData.mType == ESM::Clothing::Skirt)
                        {
                            reserve(parts, ESM::PRT_Groin, priority);
                            reserve(parts, ESM::PRT_RLeg, priority);
                            reserve(parts, ESM::PRT_LLeg, priority);
                        }
                    }
                    else if (type == ESM::Armor::sRecordId)
                    {
                        const ESM::Armor* armor = store.get<ESM::Armor>().search(id);
                        if (!armor)
                            throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                        if (armor->mData.mType == ESM::Armor::Shield)
                            continue; // Owned by applyCarriedEquipment for two-handed hiding and block visuals.
                        const bool glow = !armor->mEnchant.empty();
                        const osg::Vec4f color = glow ? enchantmentColor(armor->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                        applyPartReferences(parts, armor->mParts.mParts, female, 3, store, glow, color);
                        if (armor->mData.mType == ESM::Armor::Helmet)
                            reserve(parts, ESM::PRT_Hair, 3);
                    }
                    else if (type != ESM::Weapon::sRecordId && type != ESM::Light::sRecordId
                        && type != ESM::Lockpick::sRecordId && type != ESM::Probe::sRecordId)
                        throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                }
            }

            void applyCarriedEquipment(std::span<const ESM::RefId> equipment, bool female,
                const MWWorld::ESMStore& store, bool allowMissingBone)
            {
                for (const ESM::RefId& id : equipment)
                {
                    const int type = id.empty() ? 0 : store.find(id);
                    if (type == ESM::Weapon::sRecordId)
                    {
                        const ESM::Weapon* weapon = store.get<ESM::Weapon>().search(id);
                        if (!weapon || weapon->mModel.empty())
                        {
                            if (allowMissingBone) continue;
                            throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                        }
                        const ESM::WeaponType* weapInfo = MWMechanics::getWeaponType(weapon->mData.mType);
                        if (weapInfo->mWeaponClass == ESM::WeaponType::Ammo)
                        {
                            mEquippedAmmoModel = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(weapon->mModel));
                            mEquippedAmmoType = weapon->mData.mType;
                            mEquippedAmmoEnchantGlow = !weapon->mEnchant.empty();
                            if (mEquippedAmmoEnchantGlow)
                                mEquippedAmmoGlowColor = enchantmentColor(weapon->mEnchant, store);
                            continue;
                        }
                        mEquippedWeaponType = weapon->mData.mType;
                        const bool glow = !weapon->mEnchant.empty();
                        const osg::Vec4f color = glow ? enchantmentColor(weapon->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                        mWeaponNode = attachPart(ESM::PRT_Weapon,
                            Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(weapon->mModel)),
                            weapInfo->mAttachBone, glow, &color, allowMissingBone);
                        if (mWeaponNode) mWeaponNodeMask = mWeaponNode->getNodeMask();
                    }
                    else if (type == ESM::Lockpick::sRecordId)
                    {
                        const ESM::Lockpick* lockpick = store.get<ESM::Lockpick>().search(id);
                        if (lockpick && !lockpick->mModel.empty())
                        {
                            mEquippedWeaponType = ESM::Weapon::PickProbe;
                            mWeaponNode = attachPart(ESM::PRT_Weapon,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(lockpick->mModel)),
                                {}, false, nullptr, allowMissingBone);
                            if (mWeaponNode) mWeaponNodeMask = mWeaponNode->getNodeMask();
                        }
                    }
                    else if (type == ESM::Probe::sRecordId)
                    {
                        const ESM::Probe* probe = store.get<ESM::Probe>().search(id);
                        if (probe && !probe->mModel.empty())
                        {
                            mEquippedWeaponType = ESM::Weapon::PickProbe;
                            mWeaponNode = attachPart(ESM::PRT_Weapon,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(probe->mModel)),
                                {}, false, nullptr, allowMissingBone);
                            if (mWeaponNode) mWeaponNodeMask = mWeaponNode->getNodeMask();
                        }
                    }
                    else if (type == ESM::Armor::sRecordId)
                    {
                        const ESM::Armor* armor = store.get<ESM::Armor>().search(id);
                        if (armor && armor->mData.mType == ESM::Armor::Shield)
                        {
                            const auto shieldMesh = resolveShieldMesh(*armor, female, store);
                            if (shieldMesh)
                            {
                                mShieldHitSoundId = resolveShieldHitSound(*armor, store);
                                const bool glow = !armor->mEnchant.empty();
                                const osg::Vec4f color = glow ? enchantmentColor(armor->mEnchant, store) : osg::Vec4f(1.f, 1.f, 1.f, 1.f);
                                mCarriedLeftNode = attachPart(ESM::PRT_Shield, *shieldMesh, {}, glow, &color, allowMissingBone);
                                if (mCarriedLeftNode) mCarriedLeftNodeMask = mCarriedLeftNode->getNodeMask();
                            }
                        }
                    }
                    else if (type == ESM::Light::sRecordId)
                    {
                        const ESM::Light* light = store.get<ESM::Light>().search(id);
                        if (light && !light->mModel.empty())
                        {
                            mHasTorch = true;
                            mCarriedLeftNode = attachPart(ESM::PRT_Shield,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(light->mModel)),
                                {}, false, nullptr, allowMissingBone);
                            if (mCarriedLeftNode) mCarriedLeftNodeMask = mCarriedLeftNode->getNodeMask();
                        }
                    }
                }
            }

            osg::ref_ptr<osg::Node> attachPart(ESM::PartReferenceType type, VFS::Path::NormalizedView mesh,
                std::string_view boneOverride = {}, bool enchantedGlow = false,
                const osg::Vec4f* glowColor = nullptr, bool allowMissingBone = false)
            {
                const NodeMap& nodes = getNodeMap();
                std::string_view boneName = NpcAnimation::getBodyPartBone(type);
                if (!boneOverride.empty() && nodes.contains(boneOverride))
                    boneName = boneOverride;
                const auto found = nodes.find(boneName);
                if (found == nodes.end())
                {
                    if (allowMissingBone)
                        return nullptr;
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                }
                if (allowMissingBone && !mResourceSystem->getVFS()->exists(mesh))
                    return nullptr;
                osg::ref_ptr<const osg::Node> templateNode = mResourceSystem->getSceneManager()->getTemplate(mesh);
                const std::string_view filter = type == ESM::PRT_Hair ? std::string_view("hair") : boneName;
                osg::ref_ptr<osg::Node> attached = SceneUtil::attach(
                    std::move(templateNode), mObjectRoot, filter, found->second, mResourceSystem->getSceneManager());
                if (enchantedGlow && glowColor)
                    SceneUtil::addEnchantedGlow(attached, mResourceSystem, *glowColor);
                if (attached->getNumChildrenRequiringUpdateTraversal() > 0)
                {
                    if (type == ESM::PRT_Head)
                    {
                        SceneUtil::ForceControllerSourcesVisitor visitor(mStaticControllerTime);
                        attached->accept(visitor);
                    }
                    else if (type == ESM::PRT_Weapon)
                    {
                        SceneUtil::AssignControllerSourcesVisitor visitor(mWeaponTime);
                        attached->accept(visitor);
                    }
                    else
                    {
                        SceneUtil::AssignControllerSourcesVisitor visitor(mAnimationTimePtr[0]);
                        attached->accept(visitor);
                    }
                }
                return attached;
            }

            std::shared_ptr<NullAnimationTime> mStaticControllerTime;
            std::shared_ptr<ReplicatedWeaponAnimationTime> mWeaponTime;
            osg::ref_ptr<osg::Node> mWeaponNode;
            osg::ref_ptr<osg::Node> mCarriedLeftNode;
            osg::ref_ptr<osg::Node> mArrowNode;
            osg::ref_ptr<osg::Group> mArrowParent;
            osg::Node::NodeMask mWeaponNodeMask = ~0u;
            osg::Node::NodeMask mCarriedLeftNodeMask = ~0u;
            VFS::Path::Normalized mEquippedAmmoModel;
            int mEquippedAmmoType = ESM::Weapon::None;
            bool mEquippedAmmoEnchantGlow = false;
            osg::Vec4f mEquippedAmmoGlowColor{ 1.f, 1.f, 1.f, 1.f };
            ESM::RefId mShieldHitSoundId;
            bool mBipedal = true;
            bool mWerewolf = false;
            bool mHasTorch = false;
            bool mSwimming = false;
            bool mHasInitialDrawState = false;
            int mEquippedWeaponType = ESM::Weapon::HandToHand;
            unsigned mDrawState = 0;
            std::string mTransitionGroup;
            float mWeaponAttachTime = -1.f;
            float mWeaponDetachTime = -1.f;
            bool mWeaponAttachPending = false;
            bool mWeaponDetachPending = false;
            bool mAnimationFallback = false;
            bool mDead = false;
            std::optional<ReplicatedActorLocomotion> mLocomotion;
            std::string mCurrentIdle;
            int mCurrentIdlePriority = MWMechanics::Priority_Default;
            std::string mCurrentMovement;
            int mCurrentMovementPriority = MWMechanics::Priority_Movement;
            BlendMask mCurrentMovementMask = BlendMask_All;
            std::uint8_t mAmbientIdle = 0;
            std::string mAmbientIdleGroup;
        };
    }

    bool isValidReplicatedActorPose(const ESM::Position& position) noexcept
    {
        return std::ranges::all_of(position.pos, [](float value) { return std::isfinite(value); })
            && std::ranges::all_of(position.rot, [](float value) { return std::isfinite(value); });
    }

    ReplicatedActorResult Objects::insertReplicatedActor(
        const MWWorld::Ptr& ptr, const MWWorld::ESMStore& store, std::optional<std::span<const ESM::RefId>> equipment)
    {
        const ReplicatedActorResult capacity = replicatedActorCapacityResult(mReplicatedActors.size());
        if (capacity != ReplicatedActorResult::Accepted)
            return capacity;
        if (mReplicatedActors.contains(ptr.mRef) || mObjects.contains(ptr.mRef))
            return ReplicatedActorResult::LifecycleViolation;

        // Focus picking needs the replica's Ptr; other scene rays continue to
        // exclude Mask_ReplicatedActor unless they explicitly opt in.
        insertBegin(ptr, true);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_ReplicatedActor);
        ptr.getRefData().getBaseNode()->setAttitude(makeActorRootRotation(ptr.getRefData().getPosition()));
        try
        {
            osg::ref_ptr<ReplicatedActorAnimation> animation(new ReplicatedActorAnimation(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem, store, equipment, false));
            const bool fallback = animation->animationFallback();
            mReplicatedActors.emplace(ptr.mRef, std::move(animation));
            return fallback ? ReplicatedActorResult::AnimationFallback : ReplicatedActorResult::Accepted;
        }
        catch (const BuildFailure& failure)
        {
            if (ptr.getRefData().getBaseNode()->getNumParents() != 0)
                ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
            return failure.result();
        }
        catch (...)
        {
            if (ptr.getRefData().getBaseNode()->getNumParents() != 0)
                ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
            return ReplicatedActorResult::ResourceLoadFailed;
        }
    }

    ReplicatedActorResult Objects::insertReplicatedWerewolf(
        const MWWorld::Ptr& ptr, const MWWorld::ESMStore& store)
    {
        const ReplicatedActorResult capacity = replicatedActorCapacityResult(mReplicatedActors.size());
        if (capacity != ReplicatedActorResult::Accepted)
            return capacity;
        if (mReplicatedActors.contains(ptr.mRef) || mObjects.contains(ptr.mRef))
            return ReplicatedActorResult::LifecycleViolation;

        insertBegin(ptr, true);
        ptr.getRefData().getBaseNode()->setNodeMask(Mask_ReplicatedActor);
        ptr.getRefData().getBaseNode()->setAttitude(makeActorRootRotation(ptr.getRefData().getPosition()));
        try
        {
            osg::ref_ptr<ReplicatedActorAnimation> animation(new ReplicatedActorAnimation(
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem, store, std::nullopt, true));
            const bool fallback = animation->animationFallback();
            mReplicatedActors.emplace(ptr.mRef, std::move(animation));
            return fallback ? ReplicatedActorResult::AnimationFallback : ReplicatedActorResult::Accepted;
        }
        catch (const BuildFailure& failure)
        {
            if (ptr.getRefData().getBaseNode()->getNumParents() != 0)
                ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
            return failure.result();
        }
        catch (...)
        {
            if (ptr.getRefData().getBaseNode()->getNumParents() != 0)
                ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
            return ReplicatedActorResult::ResourceLoadFailed;
        }
    }

    ReplicatedActorResult Objects::advanceReplicatedActor(const MWWorld::Ptr& ptr, const ESM::Position& position,
        ReplicatedActorLocomotion locomotion, float animationSeconds) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        if (!isValidReplicatedActorPose(position) || !std::isfinite(animationSeconds) || animationSeconds < 0.f)
            return ReplicatedActorResult::InvalidPose;

        try
        {
            static_cast<ReplicatedActorAnimation*>(found->second.get())->setLocomotion(locomotion);
        }
        catch (...)
        {
            return ReplicatedActorResult::ResourceLoadFailed;
        }
        ptr.getRefData().setPosition(position);
        ptr.getRefData().getBaseNode()->setPosition(position.asVec3());
        ptr.getRefData().getBaseNode()->setAttitude(makeActorRootRotation(position));
        found->second->runAnimation(animationSeconds);
        return ReplicatedActorResult::Accepted;
    }

    ReplicatedActorResult Objects::setReplicatedActorDead(const MWWorld::Ptr& ptr, bool dead) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            static_cast<ReplicatedActorAnimation*>(found->second.get())->setDead(dead);
            return ReplicatedActorResult::Accepted;
        }
        catch (...)
        {
            return ReplicatedActorResult::ResourceLoadFailed;
        }
    }

    ReplicatedActorResult Objects::setReplicatedActorCast(const MWWorld::Ptr& ptr, bool active, unsigned range, float completion) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            return static_cast<ReplicatedActorAnimation*>(found->second.get())->setCast(active, range, completion)
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::AnimationFallback;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    Animation* Objects::getReplicatedActorAnimation(const MWWorld::Ptr& ptr)
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        return found == mReplicatedActors.end() ? nullptr : found->second.get();
    }

    ReplicatedActorResult Objects::setReplicatedActorKnockout(const MWWorld::Ptr& ptr,
        unsigned state, unsigned frame) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            return found->second->setCommittedKnockout(state, frame)
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::ResourceLoadFailed;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::setReplicatedActorMelee(const MWWorld::Ptr& ptr, std::string_view group,
        unsigned phase, unsigned direction, float strength, float completion) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            const bool ok = found->second->setCommittedMelee(group, phase, direction, strength, completion);
            static_cast<ReplicatedActorAnimation*>(found->second.get())->refreshWeaponVisibility();
            return ok ? ReplicatedActorResult::Accepted : ReplicatedActorResult::ResourceLoadFailed;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::setReplicatedActorCharge(const MWWorld::Ptr& ptr, std::string_view group,
        unsigned chargeState, float completion) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            const bool ok = found->second->setCommittedCharge(group, chargeState, completion);
            static_cast<ReplicatedActorAnimation*>(found->second.get())->refreshWeaponVisibility();
            return ok ? ReplicatedActorResult::Accepted : ReplicatedActorResult::ResourceLoadFailed;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::setReplicatedActorDrawState(const MWWorld::Ptr& ptr, unsigned drawState) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            return static_cast<ReplicatedActorAnimation*>(found->second.get())->setDrawState(drawState)
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::InvalidPose;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::setReplicatedActorSwimming(const MWWorld::Ptr& ptr, bool swimming) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            static_cast<ReplicatedActorAnimation*>(found->second.get())->setSwimming(swimming);
            return ReplicatedActorResult::Accepted;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::setReplicatedActorAmbientAi(const MWWorld::Ptr& ptr, std::uint8_t idleAnim,
        bool headTracking, float headYaw, float headPitch) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            static_cast<ReplicatedActorAnimation*>(found->second.get())
                ->setAmbientAi(idleAnim, headTracking, headYaw, headPitch);
            return ReplicatedActorResult::Accepted;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::playReplicatedActorBlock(const MWWorld::Ptr& ptr) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            return static_cast<ReplicatedActorAnimation*>(found->second.get())->playBlock()
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::AnimationFallback;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult Objects::playReplicatedActorAction(
        const MWWorld::Ptr& ptr, ReplicatedActorAction action) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end() || ptr.getRefData().getBaseNode() == nullptr)
            return ReplicatedActorResult::LifecycleViolation;
        try
        {
            return static_cast<ReplicatedActorAnimation*>(found->second.get())->playAction(action)
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::AnimationFallback;
        }
        catch (...)
        {
            return ReplicatedActorResult::ResourceLoadFailed;
        }
    }

    bool Objects::removeReplicatedActor(const MWWorld::Ptr& ptr) noexcept
    {
        const auto found = mReplicatedActors.find(ptr.mRef);
        if (found == mReplicatedActors.end())
            return false;
        found->second->removeFromScene();
        mUnrefQueue.push(std::move(found->second));
        mReplicatedActors.erase(found);
        if (ptr.getRefData().getBaseNode() != nullptr)
        {
            if (ptr.getRefData().getBaseNode()->getNumParents() != 0)
                ptr.getRefData().getBaseNode()->getParent(0)->removeChild(ptr.getRefData().getBaseNode());
            ptr.getRefData().setBaseNode(nullptr);
        }
        return true;
    }

    class ReplicatedActor::Impl
    {
    public:
        Impl(RenderingManager& rendering, const MWWorld::ESMStore& store, const ESM::RefId& npcRecord,
            MWWorld::CellStore& cell, const ESM::Position& position,
            std::optional<std::span<const ESM::RefId>> equipment, float scale, const ESM::NPC* body, bool werewolf)
            : mRendering(rendering)
            , mBody(body ? std::optional(*body) : std::nullopt)
            , mReference(store, npcRecord)
            , mPtr(mReference.getPtr().mRef, &cell)
        {
            if (mBody)
            {
                if (mPtr.getType() != ESM::REC_NPC_ || mBody->mId != npcRecord)
                    throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                // Per-replica ownership keeps winning content and other players untouched.
                mPtr.get<ESM::NPC>()->mBase = &*mBody;
            }
            if (mPtr.getType() != ESM::REC_NPC_ && mPtr.getType() != ESM::REC_CREA)
                throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
            if (!isValidReplicatedActorPose(position) || !std::isfinite(scale) || scale <= 0)
                throw BuildFailure(ReplicatedActorResult::InvalidPose);
            mPtr.getCellRef().setScale(scale);
            mPtr.getRefData().setPosition(position);
            if (const auto script = mPtr.getClass().getScript(mPtr); !script.empty())
                if (const auto* record = store.get<ESM::Script>().search(script))
                    mPtr.getRefData().setLocals(*record);
            mCreateResult = werewolf
                ? mRendering.getObjects().insertReplicatedWerewolf(mPtr, store)
                : mRendering.getObjects().insertReplicatedActor(mPtr, store, equipment);
            if (!replicatedActorResultAccepted(mCreateResult))
                throw BuildFailure(mCreateResult);
        }

        ~Impl()
        {
            // Attached stock cast/hit sounds retain this ManualRef. Detach them
            // before freeing it, including appearance replacement and cell unload.
            MWBase::Environment::get().getSoundManager()->stopSound3D(mPtr);
            mRendering.getObjects().removeReplicatedActor(mPtr);
        }

        ReplicatedActorResult update(
            const ESM::Position& position, ReplicatedActorLocomotion locomotion, float animationSeconds) noexcept
        {
            return mRendering.getObjects().advanceReplicatedActor(mPtr, position, locomotion, animationSeconds);
        }

        ReplicatedActorResult setDead(bool dead) noexcept
        {
            return mRendering.getObjects().setReplicatedActorDead(mPtr, dead);
        }

        ReplicatedActorResult setCast(bool active, unsigned range, float completion) noexcept
        { return mRendering.getObjects().setReplicatedActorCast(mPtr, active, range, completion); }
        Animation* animation() const { return mRendering.getObjects().getReplicatedActorAnimation(mPtr); }
        ReplicatedActorResult setKnockout(unsigned state, unsigned frame) noexcept
        { return mRendering.getObjects().setReplicatedActorKnockout(mPtr, state, frame); }
        ReplicatedActorResult setMelee(std::string_view group, unsigned phase, unsigned direction,
            float strength, float completion) noexcept
        { return mRendering.getObjects().setReplicatedActorMelee(mPtr, group, phase, direction, strength, completion); }
        ReplicatedActorResult setCharge(std::string_view group, unsigned chargeState, float completion) noexcept
        { return mRendering.getObjects().setReplicatedActorCharge(mPtr, group, chargeState, completion); }
        ReplicatedActorResult setDrawState(unsigned drawState) noexcept
        { return mRendering.getObjects().setReplicatedActorDrawState(mPtr, drawState); }
        ReplicatedActorResult setSwimming(bool swimming) noexcept
        { return mRendering.getObjects().setReplicatedActorSwimming(mPtr, swimming); }
        ReplicatedActorResult setAmbientAi(
            std::uint8_t idleAnim, bool headTracking, float headYaw, float headPitch) noexcept
        { return mRendering.getObjects().setReplicatedActorAmbientAi(mPtr, idleAnim, headTracking, headYaw, headPitch); }
        ReplicatedActorResult playBlock() noexcept
        { return mRendering.getObjects().playReplicatedActorBlock(mPtr); }

        ReplicatedActorResult playAction(ReplicatedActorAction action) noexcept
        {
            return mRendering.getObjects().playReplicatedActorAction(mPtr, action);
        }

        ReplicatedActorResult createResult() const noexcept { return mCreateResult; }
        const MWWorld::Ptr& ptr() const noexcept { return mPtr; }

    private:
        RenderingManager& mRendering;
        std::optional<ESM::NPC> mBody;
        MWWorld::ManualRef mReference;
        MWWorld::Ptr mPtr;
        ReplicatedActorResult mCreateResult = ReplicatedActorResult::LifecycleViolation;
    };

    ReplicatedActor::ReplicatedActor(std::unique_ptr<Impl> impl) noexcept
        : mImpl(std::move(impl))
    {
    }

    ReplicatedActor::~ReplicatedActor() = default;

    ReplicatedActorResult ReplicatedActor::update(
        const ESM::Position& position, ReplicatedActorLocomotion locomotion, float animationSeconds) noexcept
    {
        if (!mImpl)
            return ReplicatedActorResult::LifecycleViolation;
        return mImpl->update(position, locomotion, animationSeconds);
    }

    ReplicatedActorResult ReplicatedActor::setDead(bool dead) noexcept
    {
        if (!mImpl)
            return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setDead(dead);
    }

    ReplicatedActorResult ReplicatedActor::setCast(bool active, unsigned range, float completion) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setCast(active, range, completion);
    }

    Animation* ReplicatedActor::animation() const { return mImpl ? mImpl->animation() : nullptr; }

    ReplicatedActorResult ReplicatedActor::preserveLocomotionFrom(const ReplicatedActor& source) noexcept
    {
        try
        {
            auto* target = dynamic_cast<ReplicatedActorAnimation*>(animation());
            const auto* prior = dynamic_cast<const ReplicatedActorAnimation*>(source.animation());
            if (!target || !prior) return ReplicatedActorResult::LifecycleViolation;
            target->preserveLocomotionFrom(*prior);
            return ReplicatedActorResult::Accepted;
        }
        catch (...) { return ReplicatedActorResult::ResourceLoadFailed; }
    }

    ReplicatedActorResult ReplicatedActor::setKnockout(unsigned state, unsigned frame) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setKnockout(state, frame);
    }

    ReplicatedActorResult ReplicatedActor::setMelee(std::string_view group, unsigned phase, unsigned direction,
        float strength, float completion) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setMelee(group, phase, direction, strength, completion);
    }

    ReplicatedActorResult ReplicatedActor::setCharge(std::string_view group, unsigned chargeState, float completion) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setCharge(group, chargeState, completion);
    }

    ReplicatedActorResult ReplicatedActor::setDrawState(unsigned drawState) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setDrawState(drawState);
    }

    ReplicatedActorResult ReplicatedActor::setSwimming(bool swimming) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setSwimming(swimming);
    }

    ReplicatedActorResult ReplicatedActor::setAmbientAi(
        std::uint8_t idleAnim, bool headTracking, float headYaw, float headPitch) noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->setAmbientAi(idleAnim, headTracking, headYaw, headPitch);
    }

    ReplicatedActorResult ReplicatedActor::playBlock() noexcept
    {
        if (!mImpl) return ReplicatedActorResult::LifecycleViolation;
        return mImpl->playBlock();
    }

    ReplicatedActorResult ReplicatedActor::playAction(ReplicatedActorAction action) noexcept
    {
        if (!mImpl)
            return ReplicatedActorResult::LifecycleViolation;
        return mImpl->playAction(action);
    }

    const MWWorld::Ptr& ReplicatedActor::ptr() const noexcept
    {
        return mImpl->ptr();
    }

    ReplicatedActor::CreateResult ReplicatedActor::create(RenderingManager& rendering, const MWWorld::ESMStore& store,
        const ESM::RefId& npcRecord, MWWorld::CellStore& cell, const ESM::Position& position,
        std::optional<std::span<const ESM::RefId>> equipment, float scale, const ESM::NPC* body,
        bool werewolf) noexcept
    {
        try
        {
            if (npcRecord.empty())
                return { ReplicatedActorResult::InvalidAppearanceRecord, nullptr };
            const int recType = store.find(npcRecord);
            if (recType != ESM::NPC::sRecordId && recType != ESM::Creature::sRecordId)
                return { ReplicatedActorResult::InvalidAppearanceRecord, nullptr };
            auto impl = std::make_unique<Impl>(rendering, store, npcRecord, cell, position, equipment, scale, body, werewolf);
            const ReplicatedActorResult result = impl->createResult();
            return { result, std::unique_ptr<ReplicatedActor>(new ReplicatedActor(std::move(impl))) };
        }
        catch (const BuildFailure& failure)
        {
            return { failure.result(), nullptr };
        }
        catch (...)
        {
            return { ReplicatedActorResult::ResourceLoadFailed, nullptr };
        }
    }
}
