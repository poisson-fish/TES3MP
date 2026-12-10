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
#include <components/esm3/loadligh.hpp>
#include <components/esm3/loadlock.hpp>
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
#include <components/sceneutil/visitor.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/manualref.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/soundmanager.hpp"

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
        };

        class ReplicatedActorAnimation final : public Animation
        {
        public:
            ReplicatedActorAnimation(const MWWorld::Ptr& ptr, osg::ref_ptr<osg::Group> parentNode,
                Resource::ResourceSystem* resourceSystem, const MWWorld::ESMStore& store,
                std::optional<std::span<const ESM::RefId>> equipment)
                : Animation(ptr, std::move(parentNode), resourceSystem, Context::ReplicatedActor)
                , mStaticControllerTime(std::make_shared<NullAnimationTime>())
            {
                if (mPtr.getType() == ESM::REC_CREA)
                {
                    const ESM::Creature* creature = mPtr.get<ESM::Creature>()->mBase;
                    if (creature == nullptr || creature->mModel.empty())
                        throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                    const VFS::Path::Normalized model
                        = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(creature->mModel));
                    const std::string skeleton
                        = Misc::ResourceHelpers::correctActorModelPath(model, mResourceSystem->getVFS());
                    requireResource(VFS::Path::Normalized(skeleton));
                    setObjectRoot(skeleton, false, false, true);
                    if ((creature->mFlags & ESM::Creature::Bipedal) != 0)
                        addAnimSource(Settings::models().mXbaseanim.get(), skeleton);
                    addAnimSource(skeleton, skeleton);
                    setAccumulation(osg::Vec3f(1.f, 1.f, 0.f));
                    mAnimationFallback = !hasAnimation("idle");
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
                const std::string defaultSkeleton = Misc::ResourceHelpers::correctActorModelPath(
                    VFS::Path::toNormalized(getActorSkeleton(false, female, beast, false)), mResourceSystem->getVFS());
                std::string skeleton = defaultSkeleton;
                bool customModel = false;
                if (!npc->mModel.empty())
                {
                    const VFS::Path::Normalized model
                        = Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(npc->mModel));
                    customModel = !isDefaultActorSkeleton(model);
                    skeleton = Misc::ResourceHelpers::correctActorModelPath(model, mResourceSystem->getVFS());
                }
                requireResource(VFS::Path::Normalized(skeleton));

                std::array<AppearancePart, ESM::PRT_Count> parts;
                const auto& bodyParts = NpcAnimation::getBodyParts(npc->mRace, female, false, false);
                for (std::size_t index = ESM::PRT_Neck; index < ESM::PRT_Count; ++index)
                {
                    if (bodyParts[index] != nullptr)
                        assign(parts, static_cast<ESM::PartReferenceType>(index), 1, bodyParts[index]);
                }
                assignNamed(parts, ESM::PRT_Head, 1, npc->mHead, store);
                assignNamed(parts, ESM::PRT_Hair, 1, npc->mHair, store);
                if (equipment)
                    applyEquipment(parts, *equipment, female, store);
                else
                    applyEquipment(parts, *npc, female, store);

                for (const AppearancePart& part : parts)
                    if (part.mesh)
                        requireResource(*part.mesh);

                setObjectRoot(skeleton, true, true, false);
                for (std::size_t index = 0; index < parts.size(); ++index)
                    if (parts[index].mesh)
                        attachPart(static_cast<ESM::PartReferenceType>(index), *parts[index].mesh);
                if (equipment)
                    applyCarriedEquipment(*equipment, store);

                const std::string_view base = Settings::models().mXbaseanim.get().value();
                if (!base.empty())
                    addAnimSource(base, skeleton);
                if (defaultSkeleton != base)
                    addAnimSource(defaultSkeleton, skeleton);
                if (customModel)
                    addAnimSource(skeleton, skeleton);
                if (beast && npc->mRace.contains("argonian"))
                    addAnimSource(Settings::models().mXargonianswimkna.get().value(), skeleton);

                // Canonical snapshots own horizontal root motion. Reset the animation root each frame.
                setAccumulation(osg::Vec3f(1.f, 1.f, 0.f));
                mAnimationFallback = !hasAnimation("idle");
                if (!mAnimationFallback)
                    setLocomotion(ReplicatedActorLocomotion::Idle);
            }

            bool animationFallback() const noexcept { return mAnimationFallback; }

            void setLocomotion(ReplicatedActorLocomotion locomotion)
            {
                if (mAnimationFallback || mDead || (mLocomotion && *mLocomotion == locomotion))
                    return;
                std::array<std::string_view, 3> candidates{ replicatedActorAnimationGroup(locomotion), "idle", {} };
                switch (locomotion)
                {
                    case ReplicatedActorLocomotion::RunForward:
                        candidates[1] = "walkforward";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::RunBack:
                        candidates[1] = "walkback";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::RunLeft:
                        candidates[1] = "walkleft";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::RunRight:
                        candidates[1] = "walkright";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::SneakForward:
                        candidates[1] = "walkforward";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::SneakBack:
                        candidates[1] = "walkback";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::SneakLeft:
                        candidates[1] = "walkleft";
                        candidates[2] = "idle";
                        break;
                    case ReplicatedActorLocomotion::SneakRight:
                        candidates[1] = "walkright";
                        candidates[2] = "idle";
                        break;
                    default:
                        break;
                }
                const auto selected = std::ranges::find_if(
                    candidates, [&](std::string_view group) { return !group.empty() && hasAnimation(group); });
                if (selected == candidates.end())
                    return;
                if (mCurrentGroup == *selected)
                {
                    mLocomotion = locomotion;
                    return;
                }
                if (!mCurrentGroup.empty())
                    disable(mCurrentGroup);
                play(*selected, 1, BlendMask_All, false, 1.f, "start", "stop", 0.f,
                    std::numeric_limits<std::uint32_t>::max(), true);
                mCurrentGroup = *selected;
                mLocomotion = locomotion;
            }

            void preserveLocomotionFrom(const ReplicatedActorAnimation& source)
            {
                if (!source.mLocomotion || source.mDead || source.mCurrentGroup.empty()) return;
                setLocomotion(*source.mLocomotion);
                if (mAnimationFallback || mCurrentGroup.empty()) return;
                float completion = 0.f, speed = 1.f;
                uint32_t loops = 0;
                if (!source.getInfo(source.mCurrentGroup, &completion, &speed, &loops)) return;
                disable(mCurrentGroup);
                play(mCurrentGroup, 1, BlendMask_All, false, speed, "start", "stop", completion, loops, true);
            }

            void setDead(bool dead)
            {
                if (mAnimationFallback || mDead == dead)
                    return;
                if (!mCurrentGroup.empty())
                    disable(mCurrentGroup);
                mCurrentGroup = {};
                mLocomotion.reset();
                mDead = dead;
                if (dead && hasAnimation("death1"))
                {
                    play("death1", 1, BlendMask_All, false, 1.f, "start", "stop", 0.f, 0, false);
                    mCurrentGroup = "death1";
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
                play("spellcast", 2, BlendMask_All, true, 1.f, names[range] + " start", names[range] + " stop",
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
            void requireResource(VFS::Path::NormalizedView mesh) const
            {
                if (!mResourceSystem->getVFS()->exists(mesh))
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
            }

            static void assign(std::array<AppearancePart, ESM::PRT_Count>& parts, ESM::PartReferenceType type,
                int priority, const ESM::BodyPart* bodyPart)
            {
                if (static_cast<std::size_t>(type) >= parts.size())
                    throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                if (priority <= parts[type].priority)
                    return;
                parts[type].priority = priority;
                parts[type].mesh.reset();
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
                const MWWorld::ESMStore& store)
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
                    assign(parts, static_cast<ESM::PartReferenceType>(reference.mPart), priority, bodyPart);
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
                        applyPartReferences(parts, clothing->mParts.mParts, female, priority, store);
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
                        applyPartReferences(parts, armor->mParts.mParts, female, 3, store);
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
                        applyPartReferences(parts, clothing->mParts.mParts, female, priority, store);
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
                        applyPartReferences(parts, armor->mParts.mParts, female, 3, store);
                        if (armor->mData.mType == ESM::Armor::Helmet)
                            reserve(parts, ESM::PRT_Hair, 3);
                    }
                    else if (type != ESM::Weapon::sRecordId && type != ESM::Light::sRecordId
                        && type != ESM::Lockpick::sRecordId && type != ESM::Probe::sRecordId)
                        throw BuildFailure(ReplicatedActorResult::InvalidAppearanceRecord);
                }
            }

            void applyCarriedEquipment(std::span<const ESM::RefId> equipment, const MWWorld::ESMStore& store)
            {
                for (const ESM::RefId& id : equipment)
                {
                    const int type = id.empty() ? 0 : store.find(id);
                    if (type == ESM::Weapon::sRecordId)
                    {
                        const ESM::Weapon* weapon = store.get<ESM::Weapon>().search(id);
                        if (!weapon || weapon->mModel.empty())
                            throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                        attachPart(ESM::PRT_Weapon,
                            Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(weapon->mModel)));
                    }
                    else if (type == ESM::Lockpick::sRecordId)
                    {
                        const ESM::Lockpick* lockpick = store.get<ESM::Lockpick>().search(id);
                        if (lockpick && !lockpick->mModel.empty())
                            attachPart(ESM::PRT_Weapon,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(lockpick->mModel)));
                    }
                    else if (type == ESM::Probe::sRecordId)
                    {
                        const ESM::Probe* probe = store.get<ESM::Probe>().search(id);
                        if (probe && !probe->mModel.empty())
                            attachPart(ESM::PRT_Weapon,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(probe->mModel)));
                    }
                    else if (type == ESM::Armor::sRecordId)
                    {
                        const ESM::Armor* armor = store.get<ESM::Armor>().search(id);
                        if (armor && armor->mData.mType == ESM::Armor::Shield && !armor->mModel.empty())
                            attachPart(ESM::PRT_Shield,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(armor->mModel)));
                    }
                    else if (type == ESM::Light::sRecordId)
                    {
                        const ESM::Light* light = store.get<ESM::Light>().search(id);
                        if (light && !light->mModel.empty())
                            attachPart(ESM::PRT_Shield,
                                Misc::ResourceHelpers::correctMeshPath(VFS::Path::Normalized(light->mModel)));
                    }
                }
            }

            void attachPart(ESM::PartReferenceType type, VFS::Path::NormalizedView mesh)
            {
                const std::string_view boneName = NpcAnimation::getBodyPartBone(type);
                const NodeMap& nodes = getNodeMap();
                const auto found = nodes.find(boneName);
                if (found == nodes.end())
                    throw BuildFailure(ReplicatedActorResult::MissingAppearanceDependency);
                osg::ref_ptr<const osg::Node> templateNode = mResourceSystem->getSceneManager()->getTemplate(mesh);
                const std::string_view filter = type == ESM::PRT_Hair ? std::string_view("hair") : boneName;
                osg::ref_ptr<osg::Node> attached = SceneUtil::attach(
                    std::move(templateNode), mObjectRoot, filter, found->second, mResourceSystem->getSceneManager());
                if (attached->getNumChildrenRequiringUpdateTraversal() > 0)
                {
                    if (type == ESM::PRT_Head)
                    {
                        SceneUtil::ForceControllerSourcesVisitor visitor(mStaticControllerTime);
                        attached->accept(visitor);
                    }
                    else
                    {
                        SceneUtil::AssignControllerSourcesVisitor visitor(mAnimationTimePtr[0]);
                        attached->accept(visitor);
                    }
                }
            }

            std::shared_ptr<NullAnimationTime> mStaticControllerTime;
            bool mAnimationFallback = false;
            bool mDead = false;
            std::optional<ReplicatedActorLocomotion> mLocomotion;
            std::string_view mCurrentGroup;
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
                ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), mResourceSystem, store, equipment));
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
            return found->second->setCommittedMelee(group, phase, direction, strength, completion)
                ? ReplicatedActorResult::Accepted : ReplicatedActorResult::ResourceLoadFailed;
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
            std::optional<std::span<const ESM::RefId>> equipment, float scale, const ESM::NPC* body)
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
            mCreateResult = mRendering.getObjects().insertReplicatedActor(mPtr, store, equipment);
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
        std::optional<std::span<const ESM::RefId>> equipment, float scale, const ESM::NPC* body) noexcept
    {
        try
        {
            if (npcRecord.empty())
                return { ReplicatedActorResult::InvalidAppearanceRecord, nullptr };
            const int recType = store.find(npcRecord);
            if (recType != ESM::NPC::sRecordId && recType != ESM::Creature::sRecordId)
                return { ReplicatedActorResult::InvalidAppearanceRecord, nullptr };
            auto impl = std::make_unique<Impl>(rendering, store, npcRecord, cell, position, equipment, scale, body);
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
