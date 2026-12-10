#include "inventory_service_internal.hpp"
#include <unordered_map>

namespace TES3MP::Native
{
    void bindDynamicActorSet(InventoryServiceBinding& binding, const DynamicActorSet& actors)
    {
        actors.validate();
        if (binding.mStaticContainers > binding.mContainers.size()
            || !binding.mBoundHits || !binding.mNavigatingActor)
            throw std::invalid_argument("Dynamic actor binding requires actor transaction resources");
        const auto primary = std::ranges::find_if(binding.mContainers, [&](const auto& owner) {
            return owner.mId.value() == binding.mNavigatingActor->actorId();
        });
        if (primary == binding.mContainers.end()) throw std::invalid_argument("Dynamic actor processing cell absent");
        const auto cell = primary->mCell;
        binding.mContainers.erase(binding.mContainers.begin() + binding.mStaticContainers, binding.mContainers.end());
        binding.mNeighborMeleeSet.resize(binding.mStaticNeighbors);
        binding.mBoundHits->resize(binding.mPlayers.size() + 1 + binding.mStaticNeighbors);
        std::erase_if(binding.mDynamicCasts, [&](const auto& entry) {
            return std::ranges::none_of(binding.mContainers, [&](const auto& owner) { return owner.mId.value() == entry.first; });
        });
        for (const auto& body : actors.bodies)
        {
            const auto found = std::ranges::find(binding.mEngineCells, body.collision.cell,
                [](const auto& entry) { return entry.second; });
            if (found == binding.mEngineCells.end()) throw std::invalid_argument("Dynamic actor cell outside campaign");
            auto processingCell = found->first;
            ESM::CellRef reference;
            reference.blank();
            reference.mRefNum = body.reference;
            reference.mRefID = body.collision.record;
            std::copy(body.collision.position.begin(), body.collision.position.end(), reference.mPos.pos);
            reference.mPos.rot[2] = body.collision.yaw;
            binding.mContainers.push_back({ContainerId::fromValue(body.collision.actor).value(), processingCell,
                Position3(std::llround(double(body.collision.position[0]) * 1024),
                    std::llround(double(body.collision.position[1]) * 1024),
                    std::llround(double(body.collision.position[2]) * 1024)), body.collision.record, reference});
            auto scene = binding.mNavigatingActor;
            binding.mNeighborMeleeSet.push_back([scene, record = body.collision.record]
                (const ESM::Weapon* weapon, std::string_view mode) {
                    return scene->bindWeaponMeleeAnimation(record, weapon, std::string(mode));
                });
            auto hits = scene->bindHitAnimations(body.collision.record, true);
            std::istringstream animation(hits.resourceIdentity);
            if (Files::getHash("native-summon-animation", animation) != body.animationResources)
                throw std::invalid_argument("Dynamic actor animation resources changed");
            binding.mBoundHits->push_back(std::move(hits));
            const auto casts = scene->bindCastAnimations(body.collision.record);
            if (body.casting)
            {
                const auto& cast = *body.casting;
                const auto timing = casts.ranges.at(cast.range);
                if (cast.elapsed >= timing.stopTicks
                    || (cast.phase >= ActorCampaignCast::Released ? cast.elapsed < timing.releaseTicks
                        : cast.elapsed >= timing.releaseTicks))
                    throw std::invalid_argument("Dynamic actor cast clock differs from resources");
            }
            binding.mDynamicCasts.emplace(body.collision.actor, casts);
        }
        binding.mDynamicActors = actors;
    }


    namespace InventoryDetail
    {
        ESM::SpellList actorSpells(const MWWorld::Ptr& actor, const MWWorld::ESMStore* content)
        {
            const auto& authored = actor.getType() == ESM::NPC::sRecordId ? actor.get<ESM::NPC>()->mBase->mSpells
                : actor.get<ESM::Creature>()->mBase->mSpells;
            if (authored.mList.size() > MaximumAiMagicSources)
                throw std::invalid_argument("Native actor spell source budget exceeded");
            if (content && actor.getType() == ESM::NPC::sRecordId)
            {
                const auto* npc = actor.get<ESM::NPC>()->mBase;
                // Cache stock ESM NPC spell lists (including autoCalcNpcSpells);
                // skip caching for dynamically-constructed player mCharacterBody pointers.
                if (npc && npc == content->get<ESM::NPC>().search(npc->mId))
                {
                    static std::map<std::pair<const MWWorld::ESMStore*, const ESM::NPC*>, ESM::SpellList> sCache;
                    const auto key = std::pair{content, npc};
                    if (const auto found = sCache.find(key); found != sCache.end())
                        return found->second;
                    auto result = authored;
                    const auto* race = content->get<ESM::Race>().find(npc->mRace);
                    if (npc->mNpdtType == ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS)
                    {
                        MWMechanics::NpcStats stats(*content);
                        stats.initializeAutoStats(*npc, *content,
                            content->get<ESM::GameSetting>().find("fNPCbaseMagickaMult")->mValue.getFloat());
                        const auto calculated = MWMechanics::autoCalcNpcSpells(stats.getSkills(), stats.getAttributes(), race, *content);
                        if (calculated.size() > MaximumAiMagicSources - result.mList.size())
                            throw std::invalid_argument("Native calculated spell source budget exceeded");
                        result.mList.insert(result.mList.end(), calculated.begin(), calculated.end());
                    }
                    if (race->mPowers.mList.size() > MaximumAiMagicSources - result.mList.size())
                        throw std::invalid_argument("Native racial spell source budget exceeded");
                    result.mList.insert(result.mList.end(), race->mPowers.mList.begin(), race->mPowers.mList.end());
                    std::ranges::sort(result.mList, [](const auto& a, const auto& b) { return a < b; });
                    result.mList.erase(std::unique(result.mList.begin(), result.mList.end()), result.mList.end());
                    if (result.mList.size() > MaximumAiMagicSources)
                        throw std::invalid_argument("Native actor spell source budget exceeded");
                    if (sCache.size() < 4096)
                        sCache.emplace(key, result);
                    return result;
                }
            }
            auto result = authored;
            if (content && actor.getType() == ESM::NPC::sRecordId)
            {
                const auto* npc = actor.get<ESM::NPC>()->mBase;
                const auto* race = content->get<ESM::Race>().find(npc->mRace);
                if (npc->mNpdtType == ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS)
                {
                    MWMechanics::NpcStats stats(*content);
                    stats.initializeAutoStats(*npc, *content,
                        content->get<ESM::GameSetting>().find("fNPCbaseMagickaMult")->mValue.getFloat());
                    const auto calculated = MWMechanics::autoCalcNpcSpells(stats.getSkills(), stats.getAttributes(), race, *content);
                    if (calculated.size() > MaximumAiMagicSources - result.mList.size())
                        throw std::invalid_argument("Native calculated spell source budget exceeded");
                    result.mList.insert(result.mList.end(), calculated.begin(), calculated.end());
                }
                if (race->mPowers.mList.size() > MaximumAiMagicSources - result.mList.size())
                    throw std::invalid_argument("Native racial spell source budget exceeded");
                result.mList.insert(result.mList.end(), race->mPowers.mList.begin(), race->mPowers.mList.end());
                std::ranges::sort(result.mList, [](const auto& a, const auto& b) { return a < b; });
                result.mList.erase(std::unique(result.mList.begin(), result.mList.end()), result.mList.end());
            }
            if (result.mList.size() > MaximumAiMagicSources)
                throw std::invalid_argument("Native actor spell source budget exceeded");
            return result;
        }


        bool rangedWeapon(const ESM::Weapon* weapon, bool extended)
        {
            return weapon && (weapon->mData.mType == ESM::Weapon::MarksmanBow
                || (extended && (weapon->mData.mType == ESM::Weapon::MarksmanCrossbow
                    || weapon->mData.mType == ESM::Weapon::MarksmanThrown)));
        }

        bool rangedSources(const ESM::Weapon& weapon, const ESM::Weapon& ammunition,
            const MWWorld::ESMStore& store, const InventoryServiceBinding& binding)
        {
            const auto* type = MWMechanics::getWeaponType(weapon.mData.mType);
            if (!(type->mWeaponClass == ESM::WeaponType::Thrown ? weapon.mId == ammunition.mId
                    : type->mWeaponClass == ESM::WeaponType::Ranged && type->mAmmoType == ammunition.mData.mType))
                return false;
            if (ammunition.mEnchant.empty()) return true;
            const auto* enchantment = store.get<ESM::Enchantment>().search(ammunition.mEnchant);
            if (!enchantment) return false;
            // Stock only applies WhenStrikes at projectile contact. Other valid
            // enchantment types travel as item state and remain recoverable.
            if (enchantment->mData.mType != ESM::Enchantment::WhenStrikes)
                return enchantment->mData.mType >= ESM::Enchantment::CastOnce
                    && enchantment->mData.mType <= ESM::Enchantment::ConstantEffect;
            if (!true) return false;
            const uint64_t source = spellRecordId(ammunition.mEnchant);
            const auto effects = enchantment && enchantment->mData.mType == ESM::Enchantment::WhenStrikes
                ? prepareInstantEffects(enchantment->mEffects, store, true, true, false, true, true, true, true, true, (true && !(binding.mPersonalScripts && binding.mPersonalScripts->encounters())))
                : std::nullopt;
            return source && enchantmentBySource(store, source) == enchantment && effects;
        }

        const ESM::ObjectState* equippedAmmunition(const PlainEquipmentValues& values,
            const MWWorld::ESMStore& store, const ESM::Weapon& weapon, const InventoryServiceBinding& binding)
        {
            const bool thrown = MWMechanics::getWeaponType(weapon.mData.mType)->mWeaponClass == ESM::WeaponType::Thrown;
            const auto slot = values.mSlots[thrown ? MWWorld::InventoryStore::Slot_CarriedRight
                : MWWorld::InventoryStore::Slot_Ammunition];
            if (!slot.isSet()) return nullptr;
            const auto item = std::ranges::find(values.mObjects, slot,
                [](const auto& object) { return object.mRef.mRefNum; });
            if (item == values.mObjects.end() || item->mRef.mCount <= 0
                || store.find(item->mRef.mRefID) != ESM::Weapon::sRecordId) return nullptr;
            const auto* record = store.get<ESM::Weapon>().find(item->mRef.mRefID);
            if (!rangedSources(weapon, *record, store, binding)) return nullptr;
            return &*item;
        }

        uint64_t spellRecordId(ESM::RefId id)
        {
            if (!id.is<ESM::StringRefId>()) return 0;
            uint64_t hash = 14695981039346656037ull;
            for (unsigned char c : id.getRefIdString())
            {
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (c >= 128) return 0;
                hash = (hash ^ c) * 1099511628211ull;
            }
            return hash;
        }

        const ESM::Enchantment* enchantmentBySource(const MWWorld::ESMStore& content, uint64_t source)
        {
            const auto& records = content.get<ESM::Enchantment>();
            const size_t count = records.getSize();
            const ESM::Enchantment* first = count ? &*records.begin() : nullptr;
            struct Cache
            {
                const MWWorld::ESMStore* store = nullptr;
                size_t count = 0;
                const ESM::Enchantment* first = nullptr;
                std::unordered_map<uint64_t, const ESM::Enchantment*> bySource;
            };
            static thread_local Cache cache;
            if (cache.store != &content || cache.count != count || cache.first != first)
            {
                cache.store = &content;
                cache.count = count;
                cache.first = first;
                cache.bySource.clear();
                cache.bySource.reserve(count * 2 + 16);
                for (auto it = records.begin(); it != records.end(); ++it)
                {
                    const uint64_t id = spellRecordId(it->mId);
                    auto [slot, inserted] = cache.bySource.emplace(id, &*it);
                    if (!inserted) slot->second = nullptr;
                }
            }
            const auto found = cache.bySource.find(source);
            return found == cache.bySource.end() ? nullptr : found->second;
        }

        const ESM::Spell* spellBySource(const MWWorld::ESMStore& content, uint64_t source)
        {
            const auto& records = content.get<ESM::Spell>();
            const size_t count = records.getSize();
            const ESM::Spell* first = count ? &*records.begin() : nullptr;
            static const ESM::Spell* const ambiguous = reinterpret_cast<const ESM::Spell*>(uintptr_t{1});
            struct Cache
            {
                const MWWorld::ESMStore* store = nullptr;
                size_t count = 0;
                const ESM::Spell* first = nullptr;
                std::unordered_map<uint64_t, const ESM::Spell*> bySource;
            };
            static thread_local Cache cache;
            if (cache.store != &content || cache.count != count || cache.first != first)
            {
                cache.store = &content;
                cache.count = count;
                cache.first = first;
                cache.bySource.clear();
                cache.bySource.reserve(count * 2 + 16);
                for (const auto& spell : records)
                {
                    const uint64_t id = spellRecordId(spell.mId);
                    auto [slot, inserted] = cache.bySource.emplace(id, &spell);
                    if (!inserted) slot->second = ambiguous;
                }
            }
            const auto found = cache.bySource.find(source);
            if (found == cache.bySource.end()) return nullptr;
            if (found->second == ambiguous) throw std::invalid_argument("Native spell identity ambiguous");
            return found->second;
        }

        bool fatigueKnockout(const MWMechanics::CreatureStats& stats, bool stockBase)
        {
            return MWMechanics::isFatigueKnockout(stockBase ? stats.getFatigue().getBase() : 1.f,
                stats.getFatigue().getCurrent());
        }
        ActorCampaignCombat initialCombat(std::span<const ESM::RefId> actors, size_t playerCount,
            const MWWorld::ESMStore& content, uint32_t seed, bool stockBase,
            std::span<const uint64_t> placements)
        {
            static_assert(ActorCampaignCombat::StatCount == ESM::Attribute::Length + 3 + ESM::Skill::Length);
            if (playerCount > MaximumCanonicalPlayerEntities
                || actors.size() < playerCount + 1 || actors.size() > playerCount + MaximumCampaignActors
                || (!placements.empty() && placements.size() != actors.size() - playerCount))
                throw std::invalid_argument("Native combat actor domain invalid");
            ActorCampaignCombat result;
            result.players.resize(playerCount);
            result.playerLives.resize(playerCount);
            result.swings.resize(playerCount);
            result.playerCasts.resize(playerCount);
            result.playerCastResources.resize(playerCount);
            result.npcPlacements.assign(placements.begin(), placements.end());
            result.actors.resize(actors.size());
            result.knockedDown.resize(actors.size());
            result.knockoutFrame.resize(actors.size());
            result.hitKnockdown.resize(actors.size());
            result.hitRecoveryTicks.resize(actors.size());
            result.bodyAction.resize(actors.size());
            result.hitGroup.resize(actors.size());
            Misc::Rng::Generator rng{seed};
            result.rng = uint32_t(std::stoul(Misc::Rng::serialize(rng)));
            const float magickaMultiplier = content.get<ESM::GameSetting>().find("fNPCbaseMagickaMult")->mValue.getFloat();
            if (!std::isfinite(magickaMultiplier) || magickaMultiplier < 0 || magickaMultiplier > 1000)
                throw std::invalid_argument("Native combat magicka multiplier invalid");
            for (size_t actor = 0; actor < actors.size(); ++actor)
            {
                MWMechanics::NpcStats stats(content);
                if (const auto* creature = content.get<ESM::Creature>().search(actors[actor]))
                {
                    stats.initializeBaseStats(*creature, magickaMultiplier);
                    for (int i = 0; i < ESM::Skill::Length; ++i)
                    {
                        const auto skill = ESM::Skill::indexToRefId(i);
                        stats.getSkill(skill).setBase(MWClass::Creature::getSkill(*creature, skill, content));
                    }
                }
                else
                {
                    const auto& base = *content.get<ESM::NPC>().find(actors[actor]);
                    if (base.mNpdtType == ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS)
                        stats.initializeAutoStats(base, content, magickaMultiplier);
                    else stats.initializeExplicitStats(base, magickaMultiplier);
                }
                size_t index = 0;
                const auto capture = [&](const auto& stat) {
                    ESM::StatState<float> value;
                    stat.writeState(value);
                    result.actors[actor][index++] = {value.mBase, value.mMod, value.mCurrent,
                        value.mDamage, value.mProgress};
                };
                for (int i = 0; i < ESM::Attribute::Length; ++i)
                    capture(stats.getAttribute(ESM::Attribute::indexToRefId(i)));
                for (int i = 0; i < 3; ++i) capture(stats.getDynamic(i));
                for (int i = 0; i < ESM::Skill::Length; ++i)
                    capture(stats.getSkill(ESM::Skill::indexToRefId(i)));
                if (index != result.actors[actor].size())
                    throw std::invalid_argument("Native combat stat shape invalid");
                result.knockedDown[actor] = stats.getHealth().getCurrent() > 0
                    && fatigueKnockout(stats, stockBase);
            }
            return result;
        }
        std::pair<bool, bool> aiActorKind(const MWWorld::Ptr& actor)
        {
            if (actor.getType() == ESM::NPC::sRecordId) return {true, false};
            if (actor.getType() != ESM::Creature::sRecordId)
                throw std::invalid_argument("Native AI actor type invalid");
            return {false, actor.get<ESM::Creature>()->mBase->mData.mType == ESM::Creature::Undead};
        }
        ActorDisposition committedDisposition(const MWWorld::ESMStore& content, ESM::RefId base,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor)
        {
            const auto* npc = content.get<ESM::NPC>().search(base);
            const auto* creature = content.get<ESM::Creature>().search(base);
            if (!npc && !creature) throw std::invalid_argument("Native AI actor base missing");
            ActorDisposition result;
            result.fight = npc ? npc->mAiData.mFight : creature->mAiData.mFight;
            result.flee = npc ? npc->mAiData.mFlee : creature->mAiData.mFlee;
            const int level = npc ? npc->mNpdt.mLevel : creature->mData.mLevel;
            int fightModifier = 0, fleeModifier = 0;
            for (const auto& effect : effects)
            {
                if (effect.actor != actor || effect.magnitude <= 0) continue;
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                if (!aiDispositionEffect(id)) continue;
                if (!MWMechanics::validAiEffectTarget(id, npc != nullptr, false,
                        creature && creature->mData.mType == ESM::Creature::Undead, true)) continue;
                if (const auto delta = MWMechanics::aiDispositionDelta(id, effect.magnitude))
                {
                    auto& modifier = delta->setting == MWMechanics::AiSetting::Fight
                        ? fightModifier : fleeModifier;
                    modifier = static_cast<int>(modifier + delta->modifier);
                    if (delta->setting == MWMechanics::AiSetting::Fight) result.fightModified = true;
                }
                if (id == ESM::MagicEffect::CalmHumanoid || id == ESM::MagicEffect::CalmCreature)
                    result.calm = true;
                if (id == ESM::MagicEffect::Charm) result.charm += effect.magnitude;
                if ((id == ESM::MagicEffect::CommandHumanoid || id == ESM::MagicEffect::CommandCreature)
                    && effect.magnitude >= level) result.commanded = true;
            }
            result.fight += fightModifier; result.flee += fleeModifier;
            return result;
        }
        ESM::StatState<float> combatStat(const std::array<float, 5>& fields)
        {
            ESM::StatState<float> value;
            value.mBase = fields[0]; value.mMod = fields[1]; value.mCurrent = fields[2];
            value.mDamage = fields[3]; value.mProgress = fields[4];
            return value;
        }
        bool absorbStat(ESM::RefId id)
        { return id == ESM::MagicEffect::AbsorbAttribute || id == ESM::MagicEffect::AbsorbSkill; }
        int drainDynamic(ESM::RefId id)
        {
            if (id == ESM::MagicEffect::DrainHealth) return 0;
            if (id == ESM::MagicEffect::DrainMagicka) return 1;
            if (id == ESM::MagicEffect::DrainFatigue) return 2;
            return -1;
        }
        int absorbDynamic(ESM::RefId id)
        {
            if (id == ESM::MagicEffect::AbsorbHealth) return 0;
            if (id == ESM::MagicEffect::AbsorbMagicka) return 1;
            if (id == ESM::MagicEffect::AbsorbFatigue) return 2;
            return -1;
        }
        bool hasParalysis(std::span<const ActorCampaignTimedEffect> effects, size_t actor)
        {
            return std::ranges::any_of(effects, [actor](const auto& effect) {
                return effect.actor == actor && effect.magnitude > 0
                    && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Paralyze));
            });
        }
        void applyEffectStats(MWMechanics::NpcStats& stats, const MWWorld::ESMStore& content,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor, float direction,
            CombatPlayerCount players)
        {
            for (const auto& effect : effects)
            {
                if (!effect.argument || permanentStatEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))) continue;
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                const float magnitude = effect.magnitude * direction;
                const float multiplier = content.get<ESM::GameSetting>().find(actor < players.count ? "fPCbaseMagickaMult" : "fNPCbaseMagickaMult")->mValue.getFloat();
                const bool attribute = effect.argument <= 8;
                const auto argument = attribute ? ESM::Attribute::indexToRefId(int(effect.argument) - 1)
                    : ESM::Skill::indexToRefId(int(effect.argument) - 9);
                if (effect.actor == actor)
                {
                    if (id == ESM::MagicEffect::FortifyAttribute)
                        MWMechanics::modifyFortifyAttribute(stats, argument, magnitude, effect.sourceKind == 5, multiplier);
                    else if (id == ESM::MagicEffect::FortifySkill)
                    {
                        if (effect.sourceKind == 5)
                        {
                            auto& skill = stats.getSkill(argument); skill.setBase(skill.getBase() + magnitude);
                        }
                        else MWMechanics::modifyFortifySkill(stats, argument, magnitude);
                    }
                    else if (id == ESM::MagicEffect::DrainAttribute || id == ESM::MagicEffect::AbsorbAttribute)
                        MWMechanics::modifyAttributeDamage(stats, argument, magnitude, multiplier);
                    else if (id == ESM::MagicEffect::DrainSkill || id == ESM::MagicEffect::AbsorbSkill)
                        MWMechanics::modifySkillDamage(stats, argument, magnitude);
                    stats.getMagicEffects().add(MWMechanics::EffectKey(id, argument), MWMechanics::EffectParam(magnitude));
                }
                if (absorbStat(id) && effect.beneficiary == actor + 1)
                {
                    if (attribute) MWMechanics::modifyFortifyAttribute(stats, argument, magnitude, false, multiplier);
                    else MWMechanics::modifyFortifySkill(stats, argument, magnitude);
                }
            }
        }
        MWMechanics::NpcStats loadCombatStats(const MWWorld::ESMStore& content,
            const std::array<std::array<float, 5>, ActorCampaignCombat::StatCount>& fields,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor,
            CombatPlayerCount players, bool werewolf)
        {
            MWMechanics::NpcStats stats(content);
            if (werewolf) stats.setWerewolf(true);
            size_t index = 0;
            for (int i = 0; i < ESM::Attribute::Length; ++i)
            {
                MWMechanics::AttributeValue value;
                value.readState(combatStat(fields[index++]));
                stats.setAttribute(ESM::Attribute::indexToRefId(i), value, 0.f);
            }
            index += 3;
            for (int i = 0; i < ESM::Skill::Length; ++i)
            {
                MWMechanics::SkillValue value;
                value.readState(combatStat(fields[index++]));
                stats.setSkill(ESM::Skill::indexToRefId(i), value);
            }
            for (const auto& effect : effects)
                if (effect.actor == actor && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::FortifyMaximumMagicka)))
                    stats.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::FortifyMaximumMagicka),
                        MWMechanics::EffectParam(effect.magnitude));
            applyEffectStats(stats, content, effects, actor, 1.f, players);
            // Saved resources already include the current equipment's derived maxima.
            // Loading overlays must not scale them again; equipment changes do that once.
            for (int i = 0; i < 3; ++i)
            {
                MWMechanics::DynamicStat<float> value;
                value.readState(combatStat(fields[ESM::Attribute::Length + i]));
                stats.setDynamic(i, value, MWWorld::TimeStamp{});
            }
            return stats;
        }
        bool timedDamage(ESM::RefId id)
        {
            return id == ESM::MagicEffect::DamageHealth || id == ESM::MagicEffect::DamageMagicka
                || id == ESM::MagicEffect::DamageFatigue || id == ESM::MagicEffect::FireDamage
                || id == ESM::MagicEffect::ShockDamage || id == ESM::MagicEffect::FrostDamage
                || id == ESM::MagicEffect::Poison || id == ESM::MagicEffect::SunDamage;
        }
        bool timedRestore(ESM::RefId id)
        {
            return id == ESM::MagicEffect::RestoreHealth
                || id == ESM::MagicEffect::RestoreMagicka
                || id == ESM::MagicEffect::RestoreFatigue;
        }

        std::optional<CandidateCondition> equippedCandidateCondition(const PlainEquipmentValues& values,
            int slot, const MWWorld::ESMStore& store)
        {
            if (slot < 0 || slot >= MWWorld::InventoryStore::Slots || !values.mSlots[slot].isSet()) return {};
            const auto found = std::ranges::find(values.mObjects, values.mSlots[slot],
                [](const auto& object) { return object.mRef.mRefNum; });
            if (found == values.mObjects.end() || found->mRef.mCount <= 0)
                throw std::invalid_argument("Native equipped candidate item missing");
            const auto type = store.find(found->mRef.mRefID);
            int maximum = 0;
            if (slot == MWWorld::InventoryStore::Slot_CarriedRight && type == ESM::Weapon::sRecordId)
            {
                const auto& weapon = *store.get<ESM::Weapon>().find(found->mRef.mRefID);
                if (!(MWMechanics::getWeaponType(weapon.mData.mType)->mFlags & ESM::WeaponType::HasHealth)) return {};
                maximum = weapon.mData.mHealth;
            }
            else if (slot != MWWorld::InventoryStore::Slot_CarriedRight && type == ESM::Armor::sRecordId)
                maximum = store.get<ESM::Armor>().find(found->mRef.mRefID)->mData.mHealth;
            else return {};
            const int condition = found->mRef.mChargeInt == -1 ? maximum : found->mRef.mChargeInt;
            if (condition < 0 || condition > maximum || !std::isfinite(found->mRef.mChargeIntRemainder)
                || found->mRef.mChargeIntRemainder <= -1.f || found->mRef.mChargeIntRemainder >= 1.f)
                throw std::invalid_argument("Native equipped candidate condition invalid");
            return CandidateCondition{{found->mRef.mRefNum, condition}, found->mRef.mChargeIntRemainder};
        }
        uint64_t gameTimeMilliseconds(const CanonicalWorldState* world)
        {
            if (!world || !world->time().daysPassed
                || world->time().millisecondsSinceMidnight >= 86400000)
                throw std::invalid_argument("Native special condition requires a valid game clock");
            return uint64_t(*world->time().daysPassed) * 86400000
                + world->time().millisecondsSinceMidnight;
        }
        bool sameCondition(const ActorCampaignCombat::ConditionSource& condition,
            size_t actor, uint64_t source)
        { return condition.actor == actor && condition.source == source; }
        bool corprusStatOverlay(ESM::RefId id)
        {
            return id == ESM::MagicEffect::DrainAttribute || id == ESM::MagicEffect::DrainSkill
                || id == ESM::MagicEffect::FortifyAttribute || id == ESM::MagicEffect::FortifySkill;
        }
        void applySafePermanentStatEffect(MWMechanics::NpcStats& target, const ESM::ENAMstruct& effect,
            float magnitude, const MWWorld::ESMStore& content, std::span<const ActorCampaignTimedEffect> effects,
            size_t actor, bool affectsBase, bool isPlayer)
        {
            if (effect.mEffectID == ESM::MagicEffect::RestoreAttribute || effect.mEffectID == ESM::MagicEffect::RestoreSkill)
            {
                const uint64_t arg = !effect.mAttribute.empty()
                    ? uint64_t(ESM::Attribute::refIdToIndex(effect.mAttribute) + 1)
                    : !effect.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(effect.mSkill) + 9) : 0;
                float drained = 0.f;
                if (arg)
                    for (const auto& active : effects)
                    {
                        if (active.actor != actor || active.argument != arg) continue;
                        const auto activeId = ESM::MagicEffect::indexToRefId(int(active.effectIndex));
                        if (activeId == ESM::MagicEffect::DrainAttribute || activeId == ESM::MagicEffect::DrainSkill || absorbStat(activeId))
                            drained += active.magnitude;
                    }
                const float currentDamage = !effect.mAttribute.empty()
                    ? target.getAttribute(effect.mAttribute).getDamage()
                    : target.getSkill(effect.mSkill).getDamage();
                magnitude = std::min(magnitude, std::max(0.f, currentDamage - drained));
                if (magnitude <= 0.f) return;
            }
            applyPermanentStatEffect(target, effect, magnitude, content, affectsBase, isPlayer);
        }
        void applyCorprusOnce(MWMechanics::NpcStats& target, const ActorCampaignTimedEffect& effect,
            const MWWorld::ESMStore& content, bool uncappedFatigue,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor, bool isPlayer)
        {
            const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
            if (permanentStatEffect(id))
            {
                ESM::ENAMstruct entry{}; entry.mEffectID = id;
                if (effect.argument <= 8) entry.mAttribute = ESM::Attribute::indexToRefId(int(effect.argument) - 1);
                else entry.mSkill = ESM::Skill::indexToRefId(int(effect.argument) - 9);
                applySafePermanentStatEffect(target, entry, effect.magnitude, content, effects, actor,
                    effect.sourceKind == 5, isPlayer);
            }
            else if (timedDamage(id) || timedRestore(id))
            {
                const int stat = id == ESM::MagicEffect::DamageMagicka || id == ESM::MagicEffect::RestoreMagicka ? 1
                    : id == ESM::MagicEffect::DamageFatigue || id == ESM::MagicEffect::RestoreFatigue ? 2 : 0;
                const MWWorld::TimeStamp deathTime{};
                MWMechanics::adjustDynamicStatValue(target, stat,
                    timedRestore(id) ? effect.magnitude : -effect.magnitude,
                    stat == 2 && uncappedFatigue, false, &deathTime);
            }
        }
        bool supportedTimedStatus(ESM::RefId id)
        {
            return supportedCombatModifier(id) || id == ESM::MagicEffect::ResistMagicka
                || id == ESM::MagicEffect::ResistNormalWeapons
                || id == ESM::MagicEffect::WeaknessToNormalWeapons
                || id == ESM::MagicEffect::ResistFire
                || id == ESM::MagicEffect::ResistFrost
                || id == ESM::MagicEffect::ResistShock
                || id == ESM::MagicEffect::ResistPoison
                || id == ESM::MagicEffect::WeaknessToFire
                || id == ESM::MagicEffect::WeaknessToFrost
                || id == ESM::MagicEffect::WeaknessToShock
                || id == ESM::MagicEffect::WeaknessToPoison
                || id == ESM::MagicEffect::WeaknessToMagicka;
        }
        void addTimedResistance(MWMechanics::NpcStats& stats,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor)
        {
            for (const auto& effect : effects)
                if (effect.actor == actor)
                {
                    if (effect.argument) continue; // Attribute/skill overlay owns these.
                    const auto id = effect.effectIndex || effect.source
                        ? ESM::MagicEffect::indexToRefId(int(effect.effectIndex))
                        : ESM::MagicEffect::ResistMagicka;
                    if (!timedDamage(id) && !timedRestore(id) && id != ESM::MagicEffect::FortifyMaximumMagicka
                        && id != ESM::MagicEffect::DisintegrateWeapon
                        && id != ESM::MagicEffect::DisintegrateArmor)
                        stats.getMagicEffects().add(MWMechanics::EffectKey(id),
                            MWMechanics::EffectParam(effect.magnitude));
                }
        }
        void stageTimedResistance(const PreparedInstantEffects& plan, int range, size_t actor,
            uint64_t tick, std::vector<ActorCampaignTimedEffect>& effects)
        {
            for (const auto& effect : plan.effects)
            {
                if (effect.mRange != range || effect.mEffectID != ESM::MagicEffect::ResistMagicka) continue;
                if (effects.size() >= MaximumActorTimedEffects
                    || tick > UINT64_MAX - uint64_t(effect.mDuration) * 30)
                    throw std::invalid_argument("Native timed effect capacity or deadline exhausted");
                effects.push_back({actor, float(effect.mMagnMin), tick + uint64_t(effect.mDuration) * 30});
            }
        }
        void stageActorEffects(const PreparedInstantEffects& plan, int range, size_t actor,
            MWMechanics::NpcStats& target, uint64_t tick, ActorCasterIdentity caster, uint64_t source,
            uint64_t sourceKind, Misc::Rng::Generator& rng, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, bool lifecycle, uint64_t ordinal,
            CombatPlayerCount players)
        {
            if (!lifecycle)
            {
                stageTimedResistance(plan, range, actor, tick, effects);
                return;
            }
            for (const auto& effect : plan.effects)
            {
                if (effect.mRange != range || effect.mDuration == 0) continue;
                if (effects.size() >= MaximumActorTimedEffects
                    || tick > UINT64_MAX - uint64_t(effect.mDuration) * 30)
                    throw std::invalid_argument("Native actor effect capacity or deadline exhausted");
                const auto* magic = content.get<ESM::MagicEffect>().search(effect.mEffectID);
                if (!magic || !source || !caster.id) throw std::invalid_argument("Native actor effect source invalid");
                const float magnitude = float(effect.mMagnMin + (effect.mMagnMin == effect.mMagnMax ? 0
                    : Misc::Rng::rollDice(effect.mMagnMax - effect.mMagnMin + 1, rng)));
                const float resistance = MWMechanics::getEffectResistance(effect.mEffectID, target,
                    100.f, target.getFatigueTerm(content),
                    bool(magic->mData.mFlags & ESM::MagicEffect::NoMagnitude), rng);
                const float applied = magnitude * (1.f - resistance / 100.f);
                if (!std::isfinite(applied) || applied < 0 || applied > 100000.f)
                    throw std::invalid_argument("Native actor effect magnitude invalid");
                if (applied == 0) continue;
                effects.push_back({actor, applied, tick + uint64_t(effect.mDuration) * 30,
                    uint64_t(ESM::MagicEffect::refIdToIndex(effect.mEffectID)), caster.id, source,
                    sourceKind, resistance, tick, uint64_t(effect.mDuration) * 30,
                    !effect.mAttribute.empty() ? uint64_t(ESM::Attribute::refIdToIndex(effect.mAttribute) + 1)
                        : !effect.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(effect.mSkill) + 9) : 0,
                    ordinal, caster.kind, caster.life});
                if (effects.back().argument) applyEffectStats(target, content, {&effects.back(), 1}, actor, 1.f, players);
                if (!effects.back().argument && !timedDamage(effect.mEffectID) && !timedRestore(effect.mEffectID))
                    target.getMagicEffects().add(MWMechanics::EffectKey(effect.mEffectID),
                        MWMechanics::EffectParam(applied));
            }
        }
        InstantSpellResult resolveActorEffects(const PreparedInstantEffects& plan, int range, size_t actor,
            MWMechanics::NpcStats& target, uint64_t tick, ActorCasterIdentity caster, uint64_t source,
            uint64_t sourceKind, Misc::Rng::Generator& rng, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, bool lifecycle, bool uncappedDamageFatigue,
            std::span<const uint64_t> ordinals, CombatPlayerCount players)
        {
            if (!lifecycle)
            {
                auto result = applyInstantEffects(plan, range, target, &rng, &content, uncappedDamageFatigue);
                stageTimedResistance(plan, range, actor, tick, effects);
                return result;
            }
            const float beforeHealth = target.getHealth().getCurrent();
            const float beforeMagicka = target.getMagicka().getCurrent();
            const float beforeFatigue = target.getFatigue().getCurrent();
            for (size_t ordinal = 0; ordinal < plan.effects.size(); ++ordinal)
            {
                const auto& effect = plan.effects[ordinal];
                if (effect.mRange != range) continue;
                const PreparedInstantEffects single{{effect}};
                if (effect.mDuration)
                    stageActorEffects(single, range, actor, target, tick, caster, source,
                        sourceKind, rng, content, effects, true, ordinals.empty() ? ordinal : ordinals[ordinal], players);
                else
                    applyInstantEffects(single, range, target, &rng, &content, uncappedDamageFatigue);
            }
            return {target.getHealth().getCurrent() - beforeHealth,
                target.getMagicka().getCurrent() - beforeMagicka,
                target.getFatigue().getCurrent() - beforeFatigue};
        }
        void saveCombatStats(std::array<std::array<float, 5>, ActorCampaignCombat::StatCount>& fields,
            const MWMechanics::NpcStats& stats,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor)
        {
            size_t index = 0;
            const auto capture = [&](const auto& stat) {
                ESM::StatState<float> value;
                stat.writeState(value);
                const std::array<float, 5> captured{value.mBase, value.mMod, value.mCurrent, value.mDamage, value.mProgress};
                if (std::ranges::any_of(captured, [](float field) { return !std::isfinite(field) || std::abs(field) > 1'000'000; }))
                    throw std::invalid_argument("Native combat stat exceeds durable bounds");
                fields[index++] = captured;
            };
            for (int i = 0; i < ESM::Attribute::Length; ++i)
                capture(stats.getAttribute(ESM::Attribute::indexToRefId(i)));
            for (int i = 0; i < 3; ++i) capture(stats.getDynamic(i));
            for (int i = 0; i < ESM::Skill::Length; ++i)
                capture(stats.getSkill(ESM::Skill::indexToRefId(i)));
            for (const auto& effect : effects)
            {
                if (!effect.argument || permanentStatEffect(ESM::MagicEffect::indexToRefId(int(effect.effectIndex)))) continue;
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                const size_t stat = effect.argument <= 8 ? size_t(effect.argument - 1) : size_t(effect.argument + 2);
                if (effect.actor == actor)
                {
                    const size_t field = id == ESM::MagicEffect::DrainAttribute || id == ESM::MagicEffect::DrainSkill
                        || absorbStat(id) ? 3 : effect.sourceKind == 5 ? 0 : 1;
                    if (field == 3) fields[stat][3] = std::max(0.f, fields[stat][3] - effect.magnitude);
                    else fields[stat][field] -= effect.magnitude;
                }
                if (absorbStat(id) && effect.beneficiary == actor + 1) fields[stat][1] -= effect.magnitude;
            }
        }

        bool reconcileConstants(const MWWorld::PlainEquipmentValues& values, size_t actor, ActorCasterIdentity caster,
            uint64_t tick, const MWWorld::ESMStore& content, bool general,
            std::vector<ActorCampaignTimedEffect>& effects, Misc::Rng::Generator* rng,
            bool expanded, bool specialConditions, bool movementEffects, bool aiDecisions,
            bool npcActor, bool undeadActor, bool levitationEnabled, bool objectEffects, bool equipmentEffects, bool summonEffects, bool passiveSelf,
            const std::function<float(size_t, ESM::RefId, bool, Misc::Rng::Generator&)>& resistance)
        {
            std::vector<ActorCampaignTimedEffect> desired;
            bool changed = false;
            for (size_t slot = 0; slot < values.mSlots.size(); ++slot)
            {
                const auto source = values.mSlots[slot];
                if (!source.isSet()) continue;
                const auto item = std::ranges::find(values.mObjects, source,
                    [](const auto& object) { return object.mRef.mRefNum; });
                if (item == values.mObjects.end())
                    throw std::invalid_argument("Native constant source item missing");
                const auto record = MWWorld::inventoryItemRecord(content, item->mRef.mRefID);
                if (!record.mConstant) continue;
                PreparedInstantEffects plan;
                if (general)
                {
                    auto prepared = prepareConstantEffects(record.mEnchant, content, expanded, specialConditions, movementEffects, aiDecisions, objectEffects, equipmentEffects, summonEffects, passiveSelf);
                    if (!prepared) throw std::invalid_argument("Native constant effects unsupported: "
                        + record.mEnchant.serializeText());
                    plan = std::move(*prepared);
                }
                else
                {
                    if (slot != MWWorld::InventoryStore::Slot_Shirt)
                        throw std::invalid_argument("Legacy constant slot unsupported");
                    const auto magnitude = MWMechanics::constantFortifyLuckMagnitude(content, record.mEnchant);
                    plan.effects.push_back({ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Luck,
                        ESM::RT_Self, 0, 0, int(magnitude), int(magnitude)});
                }
                for (size_t ordinal = 0; ordinal < plan.effects.size(); ++ordinal)
                {
                    const auto& entry = plan.effects[ordinal];
                    if (entry.mRange != ESM::RT_Self) continue;
                    if (!levitationEnabled && entry.mEffectID == ESM::MagicEffect::Levitate) continue;
                    if (aiDispositionEffect(entry.mEffectID)
                        && !MWMechanics::validAiEffectTarget(entry.mEffectID,
                            caster.kind == 1 || npcActor, caster.kind == 1, undeadActor, true)) continue;
                    const bool noMagnitude = content.get<ESM::MagicEffect>().find(entry.mEffectID)->mData.mFlags
                        & ESM::MagicEffect::NoMagnitude;
                    const uint64_t argument = !entry.mAttribute.empty()
                        ? uint64_t(ESM::Attribute::refIdToIndex(entry.mAttribute) + 1)
                        : !entry.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(entry.mSkill) + 9) : 0;
                    const auto previous = std::ranges::find_if(effects, [&](const auto& effect) {
                        return effect.actor == actor && effect.sourceKind == 3
                            && effect.source == wireId(source).value() && effect.ordinal == ordinal;
                    });
                    ActorCampaignTimedEffect effect{actor, 0, UINT64_MAX,
                        uint64_t(ESM::MagicEffect::refIdToIndex(entry.mEffectID)), caster.id,
                        wireId(source).value(), 3, 0, tick, 0, argument, ordinal, caster.kind, caster.life};
                    if (previous != effects.end())
                    {
                        if (previous->effectIndex != effect.effectIndex || previous->argument != argument
                            || previous->caster != caster.id || previous->casterKind != caster.kind
                            || previous->casterLife != caster.life || (!passiveSelf && previous->resistance != 0)
                            || previous->durationTicks != 0 || previous->expiresTick != UINT64_MAX
                            || (noMagnitude ? (previous->magnitude != 1.f
                                    && !((passiveSelf || entry.mEffectID == ESM::MagicEffect::Invisibility) && previous->magnitude == 0.f))
                                : (!(passiveSelf && previous->magnitude == 0.f) && previous->magnitude < entry.mMagnMin * (1.f - previous->resistance / 100.f))
                                    || previous->magnitude > entry.mMagnMax * (1.f - previous->resistance / 100.f))
                            || (!passiveSelf && std::floor(previous->magnitude) != previous->magnitude))
                            throw std::invalid_argument("Native constant effect disagrees with source");
                        effect = *previous;
                    }
                    else if (rng)
                    {
                        changed = true;
                        const bool objectNoop = passiveSelf && (entry.mEffectID == ESM::MagicEffect::Lock
                            || entry.mEffectID == ESM::MagicEffect::Open);
                        effect.resistance = passiveSelf && !objectNoop && resistance
                            ? resistance(actor, entry.mEffectID, noMagnitude, *rng) : 0.f;
                        effect.magnitude = objectNoop || effect.resistance >= 100.f ? 0.f : noMagnitude ? 1.f
                            : MWMechanics::rollEffectMagnitude(float(entry.mMagnMin), float(entry.mMagnMax), *rng)
                                * (1.f - effect.resistance / 100.f);
                    }
                    else if (tick) throw std::invalid_argument("Native saved constant effect missing");
                    else continue; // Initial image precedes the first composed tick.
                    if (!std::isfinite(effect.magnitude) || effect.magnitude < 0.f || effect.magnitude > 100000.f
                        || !std::isfinite(effect.resistance) || effect.resistance < -20000.f || effect.resistance > 100.f)
                        throw std::invalid_argument("Native constant resistance/magnitude exhausted");
                    if (passiveSelf && (absorbStat(entry.mEffectID) || absorbDynamic(entry.mEffectID) >= 0))
                        effect.beneficiary = actor + 1;
                    desired.push_back(effect);
                }
            }
            if (!rng)
            {
                if (tick == 0 && !desired.empty())
                    throw std::invalid_argument("Native initial image contains constant effects");
                if (std::ranges::count_if(effects, [actor](const auto& effect) {
                        return effect.actor == actor && effect.sourceKind == 3;
                    }) != desired.size())
                    throw std::invalid_argument("Native saved constant source or ordinal invalid");
                return false;
            }
            changed |= std::ranges::count_if(effects, [actor](const auto& effect) {
                return effect.actor == actor && effect.sourceKind == 3;
            }) != desired.size();
            if (!changed) return false;
            std::erase_if(effects, [actor](const auto& effect) {
                return effect.actor == actor && effect.sourceKind == 3;
            });
            if (effects.size() + desired.size() > (general ? MaximumActorTimedEffects : 16))
                throw std::invalid_argument("Native constant effect capacity exhausted");
            effects.insert(effects.end(), desired.begin(), desired.end());
            return true;
        }

        bool reconcilePassiveActorEffects(const MWWorld::Ptr& ptr, size_t actor, ActorCasterIdentity caster,
            uint64_t tick, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, Misc::Rng::Generator* rng,
            bool movementEffects, bool aiEffects, bool npcActor, bool undeadActor,
            bool levitationEnabled, bool objectEffects, bool equipmentEffects, bool summonEffects,
            bool nativeSources, bool passiveSelf)
        {
            if (!movementEffects && !aiEffects && !objectEffects && !equipmentEffects && !summonEffects) return false;
            std::vector<ActorCampaignTimedEffect> desired;
            bool changed = false;
            for (const auto id : actorSpells(ptr, nativeSources ? &content : nullptr).mList)
            {
                const auto* spell = content.get<ESM::Spell>().search(id);
                if (!spell || spell->mData.mType != ESM::Spell::ST_Ability) continue;
                const auto plan = preparePassiveActorEffects(*spell, content, movementEffects, aiEffects, objectEffects, equipmentEffects, summonEffects, passiveSelf);
                const uint64_t source = spellRecordId(id);
                if (!plan || !source || spellBySource(content, source) != spell)
                    throw std::invalid_argument("Native passive source unsupported or ambiguous: " + id.serializeText());
                for (size_t ordinal = 0; ordinal < plan->effects.size(); ++ordinal)
                {
                    const auto& entry = plan->effects[ordinal];
                    if (entry.mRange != ESM::RT_Self) continue;
                    if (!levitationEnabled && entry.mEffectID == ESM::MagicEffect::Levitate) continue;
                    if (aiDispositionEffect(entry.mEffectID)
                        && !MWMechanics::validAiEffectTarget(entry.mEffectID,
                            caster.kind == 1 || npcActor, caster.kind == 1, undeadActor, true)) continue;
                    const bool noMagnitude = content.get<ESM::MagicEffect>().find(entry.mEffectID)->mData.mFlags
                        & ESM::MagicEffect::NoMagnitude;
                    const uint64_t argument = !entry.mAttribute.empty()
                        ? uint64_t(ESM::Attribute::refIdToIndex(entry.mAttribute) + 1)
                        : !entry.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(entry.mSkill) + 9) : 0;
                    ActorCampaignTimedEffect effect{actor, 0.f, UINT64_MAX,
                        uint64_t(ESM::MagicEffect::refIdToIndex(entry.mEffectID)), caster.id,
                        source, 5, 0.f, tick, 0, argument, ordinal, caster.kind, caster.life};
                    const auto previous = std::ranges::find_if(effects, [&](const auto& active) {
                        return active.actor == actor && active.sourceKind == 5
                            && active.source == source && active.ordinal == ordinal;
                    });
                    if (previous != effects.end())
                    {
                        if (previous->effectIndex != effect.effectIndex || previous->caster != caster.id
                            || previous->casterKind != caster.kind || previous->casterLife != caster.life
                            || previous->resistance != 0.f || previous->durationTicks != 0
                            || previous->expiresTick != UINT64_MAX || previous->argument != argument
                            || (noMagnitude ? (previous->magnitude != 1.f
                                    && !((passiveSelf || entry.mEffectID == ESM::MagicEffect::Invisibility) && previous->magnitude == 0.f))
                                : (!(passiveSelf && previous->magnitude == 0.f) && previous->magnitude < entry.mMagnMin) || previous->magnitude > entry.mMagnMax)
                            || std::floor(previous->magnitude) != previous->magnitude)
                            throw std::invalid_argument("Native passive effect disagrees with source");
                        effect = *previous;
                    }
                    else if (rng)
                    {
                        changed = true;
                        effect.magnitude = passiveSelf && (entry.mEffectID == ESM::MagicEffect::Lock
                            || entry.mEffectID == ESM::MagicEffect::Open) ? 0.f : noMagnitude ? 1.f : MWMechanics::rollEffectMagnitude(
                            float(entry.mMagnMin), float(entry.mMagnMax), *rng);
                    }
                    else if (tick) throw std::invalid_argument("Native saved passive AI effect missing");
                    else continue;
                    if (passiveSelf && (absorbStat(entry.mEffectID) || absorbDynamic(entry.mEffectID) >= 0))
                        effect.beneficiary = actor + 1;
                    desired.push_back(effect);
                }
            }
            const auto existing = std::ranges::count_if(effects, [actor](const auto& effect) {
                return effect.actor == actor && effect.sourceKind == 5;
            });
            if (!rng)
            {
                if (existing != desired.size())
                    throw std::invalid_argument("Native saved passive AI membership invalid");
                return false;
            }
            changed |= existing != desired.size();
            if (!changed) return false;
            std::erase_if(effects, [actor](const auto& effect) {
                return effect.actor == actor && effect.sourceKind == 5;
            });
            if (effects.size() + desired.size() > MaximumActorTimedEffects)
                throw std::invalid_argument("Native passive effect capacity exhausted");
            effects.insert(effects.end(), desired.begin(), desired.end());
            return true;
        }

        std::optional<ActorCasterIdentity> updateEffectResources(ActorCampaignCombat& combat, size_t actor,
            const MWWorld::ESMStore& content, std::span<const ActorCampaignTimedEffect> previous,
            std::span<const ActorCampaignTimedEffect> current, bool retainKnockout)
        {
            const CombatPlayerCount players{combat.playerCount()};
            auto stats = loadCombatStats(content, combat.actors[actor], previous, actor, players);
            const MWWorld::TimeStamp deathTime{};
            std::optional<ActorCasterIdentity> death;
            for (const auto& clock : combat.passiveCorprus)
                if (clock.actor == actor && clock.worsenings
                    && std::ranges::any_of(previous, [&](const auto& effect) {
                        return effect.actor == actor && effect.source == clock.source && effect.sourceKind == clock.kind
                            && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                    })
                    && std::ranges::none_of(current, [&](const auto& effect) {
                        return effect.actor == actor && effect.source == clock.source && effect.sourceKind == clock.kind
                            && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::Corprus));
                    }))
                    for (const auto& effect : previous)
                        if (effect.actor == actor && effect.source == clock.source && effect.sourceKind == clock.kind)
                        {
                            const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                            const auto flags = content.get<ESM::MagicEffect>().find(id)->mData.mFlags;
                            if (corprusStatOverlay(id) && (flags & ESM::MagicEffect::AppliedOnce) && (flags & ESM::MagicEffect::Harmful))
                                applyEffectStats(stats, content, {&effect, 1}, actor, -float(clock.worsenings), players);
                        }
            for (const auto& effect : previous)
                if ((effect.actor == actor || effect.beneficiary == actor + 1) && effect.argument
                    && std::ranges::find(current, effect) == current.end())
                    applyEffectStats(stats, content, {&effect, 1}, actor, -1.f, players);
            for (const auto& effect : current)
                if ((effect.actor == actor || effect.beneficiary == actor + 1) && effect.argument
                    && std::ranges::find(previous, effect) == previous.end())
                    applyEffectStats(stats, content, {&effect, 1}, actor, 1.f, players);
            for (const auto& effect : previous)
                if (effect.actor == actor && stats.getHealth().getCurrent() > 0 && std::ranges::find(current, effect) == current.end())
                {
                    if (const int stat = drainDynamic(ESM::MagicEffect::indexToRefId(int(effect.effectIndex))); stat >= 0)
                        MWMechanics::restoreDynamicStat(stats, stat, effect.magnitude);
                    if (const int stat = fortifyDynamicStat(ESM::MagicEffect::indexToRefId(int(effect.effectIndex))); stat >= 0)
                    {
                        if (effect.sourceKind == 5)
                        {
                            auto value = stats.getDynamic(stat);
                            const float cur = value.getCurrent();
                            value.setBase(std::max(0.f, value.getBase() - effect.magnitude));
                            value.setCurrent(cur - effect.magnitude, true, false);
                            stats.setDynamic(stat, value, deathTime);
                        }
                        else MWMechanics::adjustDynamicStatValue(stats, stat, -effect.magnitude, true, false, &deathTime);
                    }
                    if (stats.getHealth().getCurrent() <= 0)
                        death = ActorCasterIdentity{effect.caster, effect.casterKind, effect.casterLife};
                }
            for (const auto& effect : current)
                if (effect.actor == actor && stats.getHealth().getCurrent() > 0 && std::ranges::find(previous, effect) == previous.end())
                {
                    // Cast resolution pays temporary drains itself. Source reconciliation
                    // owns the single installation of abilities and equipped constants.
                    if (effect.sourceKind == 3 || effect.sourceKind == 5)
                        if (const int stat = drainDynamic(ESM::MagicEffect::indexToRefId(int(effect.effectIndex))); stat >= 0)
                        {
                            MWMechanics::adjustDynamicStatValue(stats, stat, -effect.magnitude, true, false, &deathTime);
                            if (stats.getHealth().getCurrent() <= 0)
                                death = ActorCasterIdentity{effect.caster, effect.casterKind, effect.casterLife};
                        }
                    if (const int stat = fortifyDynamicStat(ESM::MagicEffect::indexToRefId(int(effect.effectIndex))); stat >= 0)
                    {
                        if (effect.sourceKind == 5)
                        {
                            auto value = stats.getDynamic(stat);
                            const float cur = value.getCurrent();
                            value.setBase(std::max(0.f, value.getBase() + effect.magnitude));
                            value.setCurrent(cur + effect.magnitude, false, true);
                            stats.setDynamic(stat, value, deathTime);
                        }
                        else MWMechanics::adjustDynamicStatValue(stats, stat, effect.magnitude, false, true);
                    }
                }
            const auto maximumMagicka = [actor](auto effects) {
                float sum = 0;
                for (const auto& effect : effects)
                    if (effect.actor == actor && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::FortifyMaximumMagicka))) sum += effect.magnitude;
                return sum;
            };
            const float maximumDelta = maximumMagicka(current) - maximumMagicka(previous);
            if (maximumDelta != 0)
            {
                stats.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::FortifyMaximumMagicka), MWMechanics::EffectParam(maximumDelta));
                stats.recalculateMagicka(content.get<ESM::GameSetting>().find(actor < players.count ? "fPCbaseMagickaMult" : "fNPCbaseMagickaMult")->mValue.getFloat());
            }
            saveCombatStats(combat.actors[actor], stats, current, actor);
            combat.knockedDown[actor] = stats.getHealth().getCurrent() > 0
                && (fatigueKnockout(stats, retainKnockout) || (retainKnockout && combat.knockedDown[actor]));
            return death;
        }

        ExpandedEffectResult resolveExpandedEffects(const PreparedInstantEffects& plan, int range, size_t targetIndex,
            MWMechanics::NpcStats& target, ActorCasterIdentity caster, uint64_t source, uint64_t sourceKind,
            uint64_t tick, ActorCampaignCombat& combat, std::vector<ActorCampaignTimedEffect>& effects,
            std::span<const ActorCasterIdentity> identities, const MWWorld::ESMStore& content,
            Misc::Rng::Generator& rng, bool uncappedFatigue, bool classicReflect,
            std::span<const std::pair<bool, bool>> actorKinds,
            std::span<const uint64_t> ordinals, MWMechanics::NpcStats* externalCaster,
            bool ignoreResistance, const std::function<float(size_t)>& sunExposure,
            const std::function<void(size_t, ESM::RefId, float)>& disintegrate,
            const std::function<bool(size_t, ESM::RefId)>& castable,
            const std::function<bool(ActorCampaignTimedEffect&, bool)>& equipmentMagic,
            const std::function<void(size_t, ESM::RefId)>& travelMagic,
            const std::function<void(size_t, uint64_t, uint8_t)>& presentation)
        {
            if (identities.size() != combat.actors.size() || actorKinds.size() != identities.size()
                || targetIndex >= identities.size())
                throw std::invalid_argument("Native effect participant domain invalid");
            for (const auto& active : effects)
                if (active.actor >= identities.size() || active.beneficiary > identities.size())
                    throw std::invalid_argument("Native effect participant outside bound actors");
            const CombatPlayerCount players{combat.playerCount()};
            std::vector<MWMechanics::NpcStats> owned;
            owned.reserve(combat.actors.size());
            for (size_t i = 0; i < combat.actors.size(); ++i)
                owned.push_back(loadCombatStats(content, combat.actors[i], effects, i, players,
                    i < combat.players.size() && combat.players[i].werewolf));
            std::vector<MWMechanics::NpcStats*> states;
            states.reserve(owned.size());
            for (size_t i = 0; i < owned.size(); ++i)
            {
                states.push_back(&owned[i]);
                addTimedResistance(*states[i], effects, i);
            }
            const auto found = std::ranges::find(identities, caster);
            const size_t casterIndex = size_t(found - identities.begin());
            states[targetIndex] = &target;
            if (externalCaster && casterIndex < states.size()) states[casterIndex] = externalCaster;
            const bool nonRecastable = std::ranges::all_of(plan.effects, [&](const auto& entry) {
                return entry.mRange != range || (content.get<ESM::MagicEffect>().find(entry.mEffectID)->mData.mFlags
                    & ESM::MagicEffect::NonRecastable);
            });
            if (nonRecastable && std::ranges::any_of(effects, [&](const auto& entry) {
                    return entry.actor == targetIndex && entry.source == source
                        && entry.sourceKind == sourceKind && entry.expiresTick > tick;
                })) return {{}, std::vector<std::optional<ActorCasterIdentity>>(states.size())};
            const auto prior = std::array{target.getHealth().getCurrent(), target.getMagicka().getCurrent(), target.getFatigue().getCurrent()};
            const ESM::Spell* spell = nullptr;
            const ESM::Enchantment* enchantment = nullptr;
            if (!sourceKind || sourceKind == 4 || sourceKind == 5)
                spell = spellBySource(content, source);
            else if (sourceKind != 3) enchantment = enchantmentBySource(content, source);
            if (!spell && !enchantment && !(true && sourceKind == 3)) throw std::invalid_argument("Native expanded effect source missing");
            const int cost = spell ? MWMechanics::calcSpellCost(*spell, content)
                : !enchantment ? 0 : MWMechanics::getEffectiveEnchantmentCastCost(MWMechanics::getEnchantmentCastCost(*enchantment, content),
                    casterIndex < states.size() ? states[casterIndex]->getSkill(ESM::Skill::Enchant).getModified() : 0.f);
            ExpandedEffectResult result{.deaths = std::vector<std::optional<ActorCasterIdentity>>(states.size())};
            const auto undo = [&](const ActorCampaignTimedEffect& effect) {
                if (effect.equipmentApplied && equipmentMagic)
                { auto removed = effect; equipmentMagic(removed, true); }
                for (size_t i = 0; i < states.size(); ++i) applyEffectStats(*states[i], content, {&effect, 1}, i, -1.f, players);
                const auto id = ESM::MagicEffect::indexToRefId(int(effect.effectIndex));
                auto& victim = *states[effect.actor];
                if (!effect.argument && !timedDamage(id) && !timedRestore(id)
                    && id != ESM::MagicEffect::DisintegrateWeapon
                    && id != ESM::MagicEffect::DisintegrateArmor)
                    victim.getMagicEffects().add(MWMechanics::EffectKey(id), MWMechanics::EffectParam(-effect.magnitude));
                if (const int stat = drainDynamic(id); stat >= 0 && victim.getHealth().getCurrent() > 0)
                    MWMechanics::restoreDynamicStat(victim, stat, effect.magnitude);
                const MWWorld::TimeStamp deathTime{};
                if (const int stat = fortifyDynamicStat(id); stat >= 0 && victim.getHealth().getCurrent() > 0)
                {
                    if (effect.sourceKind == 5)
                    {
                        auto value = victim.getDynamic(stat);
                        const float cur = value.getCurrent();
                        value.setBase(std::max(0.f, value.getBase() - effect.magnitude));
                        value.setCurrent(cur - effect.magnitude, true, false);
                        victim.setDynamic(stat, value, deathTime);
                    }
                    else MWMechanics::adjustDynamicStatValue(victim, stat, -effect.magnitude, true, false, &deathTime);
                }
                if (id == ESM::MagicEffect::FortifyMaximumMagicka)
                    victim.recalculateMagicka(content.get<ESM::GameSetting>().find(effect.actor < players.count ? "fPCbaseMagickaMult" : "fNPCbaseMagickaMult")->mValue.getFloat());
                if (victim.getHealth().getCurrent() <= 0)
                    result.deaths[effect.actor] = ActorCasterIdentity{effect.caster, effect.casterKind, effect.casterLife};
            };
            const auto apply = [&](auto&& self, const ESM::ENAMstruct& effect, uint64_t ordinal,
                size_t recipient, size_t author, ActorCasterIdentity attribution, bool protections) -> void {
                auto& victim = *states[recipient];
                const auto present = [&](uint8_t outcome) { if (presentation) presentation(recipient, ordinal, outcome); };
                if (victim.getHealth().getCurrent() <= 0) { present(4); return; }
                if (castable && !castable(recipient, effect.mEffectID)) { present(4); return; }
                if (effect.mEffectID == ESM::MagicEffect::Lock || effect.mEffectID == ESM::MagicEffect::Open)
                { present(4); return; }
                const auto* magic = content.get<ESM::MagicEffect>().find(effect.mEffectID);
                if (protections && recipient != author)
                {
                    const bool reflect = author < states.size() && !(magic->mData.mFlags & ESM::MagicEffect::Unreflectable)
                        && victim.getMagicEffects().getOrDefault(ESM::MagicEffect::Reflect).getMagnitude() > 0;
                    const bool absorb = victim.getMagicEffects().getOrDefault(ESM::MagicEffect::SpellAbsorption).getMagnitude() > 0;
                    for (const auto& defense : effects)
                    {
                        if (defense.actor != recipient) continue;
                        const auto outcome = MWMechanics::rollEffectProtection(
                            ESM::MagicEffect::indexToRefId(int(defense.effectIndex)), defense.magnitude, reflect, absorb, rng);
                        if (outcome == MWMechanics::EffectProtection::Reflect)
                        {
                            present(2);
                            self(self, effect, ordinal, author, classicReflect ? author : recipient,
                                classicReflect ? attribution : identities[recipient], false);
                            return;
                        }
                        if (outcome == MWMechanics::EffectProtection::Absorb)
                        { present(3); MWMechanics::restoreDynamicStat(victim, 1, float(cost)); return; }
                    }
                }
                const bool noMagnitude = magic->mData.mFlags & ESM::MagicEffect::NoMagnitude;
                const float chance = sourceKind != 4 && spell && author < states.size()
                    ? MWMechanics::getSpellSuccessChance(*spell, *states[author], content, false, false) : 100.f;
                const float resistance = ignoreResistance ? 0.f : MWMechanics::getEffectResistance(effect.mEffectID, victim,
                    chance, victim.getFatigueTerm(content), noMagnitude, rng);
                if (resistance >= 100.f) { present(1); return; }
                const float magnitude = noMagnitude ? 1.f : MWMechanics::rollEffectMagnitude(
                    float(effect.mMagnMin), float(effect.mMagnMax), rng) * (1.f - resistance / 100.f);
                if (!std::isfinite(magnitude) || magnitude < 0 || magnitude > 100000.f)
                    throw std::invalid_argument("Native expanded magnitude invalid");
                if ((aiDispositionEffect(effect.mEffectID)
                        && !MWMechanics::validAiEffectTarget(effect.mEffectID, actorKinds[recipient].first,
                            recipient < players.count, actorKinds[recipient].second, author < states.size()))
                    || (effect.mEffectID == ESM::MagicEffect::Soultrap && actorKinds[recipient].first))
                { present(5); return; }
                present(0);
                if (magnitude == 0) return;
                // Travel shares stock protection/resistance before staging the
                // recipient's marker or transform instead of a timed overlay.
                if (effect.mEffectID == ESM::MagicEffect::Mark
                    || effect.mEffectID == ESM::MagicEffect::Recall
                    || effect.mEffectID == ESM::MagicEffect::DivineIntervention
                    || effect.mEffectID == ESM::MagicEffect::AlmsiviIntervention)
                {
                    if (travelMagic) travelMagic(recipient, effect.mEffectID);
                    return;
                }
                if (wholeSourceCure(effect.mEffectID))
                {
                    std::erase_if(combat.conditions, [&](const auto& condition) {
                        if (condition.actor != recipient) return false;
                        const auto* record = spellBySource(content, condition.source);
                        if (!record || !MWMechanics::Spells::isRemovedByCure(*record, effect.mEffectID)) return false;
                        std::erase_if(effects, [&](const auto& candidate) {
                            if (candidate.actor != recipient || candidate.sourceKind != 4
                                || candidate.source != condition.source) return false;
                            undo(candidate); return true;
                        });
                        return true;
                    });
                    return;
                }
                if (const auto cured = MWMechanics::curedEffect(effect.mEffectID); !cured.empty())
                {
                    if (cured == ESM::MagicEffect::Corprus)
                    {
                        for (auto& condition : combat.conditions)
                            if (condition.actor == recipient)
                            {
                                const auto* record = spellBySource(content, condition.source);
                                if (!record || !MWMechanics::Spells::hasCorprusEffect(record)) continue;
                                for (const auto& candidate : effects)
                                    if (candidate.actor == recipient && candidate.sourceKind == 4
                                        && candidate.source == condition.source && candidate.argument)
                                    {
                                        const auto id = ESM::MagicEffect::indexToRefId(int(candidate.effectIndex));
                                        const auto* magic = content.get<ESM::MagicEffect>().find(id);
                                        if (corprusStatOverlay(id) && (magic->mData.mFlags & ESM::MagicEffect::AppliedOnce)
                                            && (magic->mData.mFlags & ESM::MagicEffect::Harmful))
                                            applyEffectStats(*states[recipient], content, {&candidate, 1}, recipient,
                                                -float(condition.worsenings), players);
                                    }
                                std::erase_if(effects, [&](const auto& candidate) {
                                    if (candidate.actor != recipient || candidate.sourceKind != 4
                                        || candidate.source != condition.source) return false;
                                    undo(candidate); return true;
                                });
                                condition.nextWorseningMs = condition.lastObservedMs = condition.worsenings = 0;
                            }
                        for (auto& clock : combat.passiveCorprus)
                            if (clock.actor == recipient && clock.nextMs)
                            {
                                for (auto& candidate : effects)
                                {
                                    if (candidate.actor != recipient || candidate.source != clock.source
                                        || candidate.sourceKind != clock.kind) continue;
                                    const auto id = ESM::MagicEffect::indexToRefId(int(candidate.effectIndex));
                                    const auto* magic = content.get<ESM::MagicEffect>().find(id);
                                    if (corprusStatOverlay(id) && (magic->mData.mFlags & ESM::MagicEffect::AppliedOnce)
                                        && (magic->mData.mFlags & ESM::MagicEffect::Harmful))
                                        applyEffectStats(victim, content, {&candidate, 1}, recipient, -float(clock.worsenings), players);
                                    undo(candidate); candidate.magnitude = 0;
                                }
                                clock.nextMs = clock.observedMs = clock.worsenings = 0;
                            }
                        return;
                    }
                    std::erase_if(effects, [&](auto& candidate) {
                        if (candidate.actor != recipient
                            || candidate.effectIndex != uint64_t(ESM::MagicEffect::refIdToIndex(cured))) return false;
                        undo(candidate);
                        if (true && (candidate.sourceKind == 3 || candidate.sourceKind == 5))
                        { candidate.magnitude = 0; return false; }
                        return true;
                    });
                    return;
                }
                if (effect.mEffectID == ESM::MagicEffect::Dispel)
                {
                    // One roll per source instance, never per effect; enchantments and passives survive.
                    const auto existing = effects;
                    std::set<std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, uint64_t>> visited;
                    for (const auto& active : existing)
                    {
                        if (active.actor != recipient || active.sourceKind != 0) continue;
                        const auto* dispelled = spellBySource(content, active.source);
                        if (dispelled && dispelled->mData.mType != ESM::Spell::ST_Spell) continue;
                        const auto key = std::tuple(active.caster, active.casterKind, active.casterLife, active.source, active.startTick);
                        if (!visited.insert(key).second || !MWMechanics::rollDispel(magnitude, rng)) continue;
                        std::erase_if(effects, [&](const auto& candidate) {
                            if (candidate.actor != recipient || candidate.sourceKind != 0
                                || std::tuple(candidate.caster, candidate.casterKind, candidate.casterLife,
                                    candidate.source, candidate.startTick) != key) return false;
                            undo(candidate); return true;
                        });
                    }
                    return;
                }
                const int drain = drainDynamic(effect.mEffectID), absorb = absorbDynamic(effect.mEffectID);
                const bool disintegration = effect.mEffectID == ESM::MagicEffect::DisintegrateWeapon
                    || effect.mEffectID == ESM::MagicEffect::DisintegrateArmor;
                const bool instant = sourceKind != 4 && effect.mDuration == 0 && (timedDamage(effect.mEffectID)
                    || timedRestore(effect.mEffectID) || absorb >= 0 || permanentStatEffect(effect.mEffectID)
                    || disintegration);
                const auto deathTime = MWWorld::TimeStamp{};
                if (instant)
                {
                    if (disintegration)
                    {
                        if (!disintegrate) throw std::invalid_argument("Native disintegration candidate unavailable");
                        disintegrate(recipient, effect.mEffectID, magnitude);
                    }
                    else if (permanentStatEffect(effect.mEffectID))
                        applySafePermanentStatEffect(victim, effect, magnitude, content, effects, recipient, false, recipient < players.count);
                    else if (absorb >= 0)
                        MWMechanics::absorbDynamicStat(victim, author < states.size() && states[author]->getHealth().getCurrent() > 0
                            ? states[author] : nullptr, absorb, magnitude, &deathTime);
                    else
                    {
                        const int stat = effect.mEffectID == ESM::MagicEffect::DamageMagicka || effect.mEffectID == ESM::MagicEffect::RestoreMagicka ? 1
                            : effect.mEffectID == ESM::MagicEffect::DamageFatigue || effect.mEffectID == ESM::MagicEffect::RestoreFatigue ? 2 : 0;
                        const float scaled = effect.mEffectID == ESM::MagicEffect::SunDamage
                            ? magnitude * (sunExposure ? sunExposure(recipient) : 0.f) : magnitude;
                        MWMechanics::adjustDynamicStatValue(victim, stat, timedRestore(effect.mEffectID) ? scaled : -scaled,
                            stat == 2 && uncappedFatigue, false, &deathTime);
                    }
                }
                else
                {
                    const uint64_t duration = std::max(uint64_t(1), uint64_t(effect.mDuration) * 30);
                    const auto sameRecast = [&](const ActorCampaignTimedEffect& existing) {
                        return sourceKind <= 2 && existing.actor == recipient && existing.source == source
                            && existing.sourceKind == sourceKind && existing.caster == attribution.id
                            && existing.casterKind == attribution.kind && existing.casterLife == attribution.life
                            && existing.ordinal == ordinal;
                    };
                    std::vector<ActorCampaignTimedEffect> replaced;
                    if (sourceKind <= 2)
                        for (const auto& existing : effects)
                            if (sameRecast(existing)) replaced.push_back(existing);
                    const int fortify = fortifyDynamicStat(effect.mEffectID);
                    const auto undoReplaced = [&](const ActorCampaignTimedEffect& old) {
                        if (old.equipmentApplied && equipmentMagic)
                        { auto removed = old; equipmentMagic(removed, true); }
                        for (size_t i = 0; i < states.size(); ++i) applyEffectStats(*states[i], content, {&old, 1}, i, -1.f, players);
                        const auto oldId = ESM::MagicEffect::indexToRefId(int(old.effectIndex));
                        auto& oldVictim = *states[old.actor];
                        if (!old.argument && !timedDamage(oldId) && !timedRestore(oldId)
                            && oldId != ESM::MagicEffect::DisintegrateWeapon
                            && oldId != ESM::MagicEffect::DisintegrateArmor)
                            oldVictim.getMagicEffects().add(MWMechanics::EffectKey(oldId), MWMechanics::EffectParam(-old.magnitude));
                        if (const int stat = drainDynamic(oldId); stat >= 0 && oldVictim.getHealth().getCurrent() > 0)
                            MWMechanics::restoreDynamicStat(oldVictim, stat, old.magnitude);
                        if (const int stat = fortifyDynamicStat(oldId); stat >= 0 && oldVictim.getHealth().getCurrent() > 0)
                            MWMechanics::adjustDynamicStatValue(oldVictim, stat, -old.magnitude, true, false, &deathTime);
                        if (oldId == ESM::MagicEffect::FortifyMaximumMagicka)
                            oldVictim.recalculateMagicka(content.get<ESM::GameSetting>().find(old.actor < players.count ? "fPCbaseMagickaMult" : "fNPCbaseMagickaMult")->mValue.getFloat());
                    };
                    if (fortify < 0 && !replaced.empty())
                    {
                        std::erase_if(effects, sameRecast);
                        for (const auto& old : replaced) undoReplaced(old);
                    }
                    if (effects.size() - (fortify >= 0 ? replaced.size() : 0) >= MaximumActorTimedEffects || tick > UINT64_MAX - duration)
                        throw std::invalid_argument("Native expanded effect capacity exhausted");
                    ActorCampaignTimedEffect active{recipient, magnitude, sourceKind == 4 ? UINT64_MAX : tick + duration,
                        uint64_t(ESM::MagicEffect::refIdToIndex(effect.mEffectID)), attribution.id, source, sourceKind,
                        resistance, tick, sourceKind == 4 ? 0 : duration, !effect.mAttribute.empty()
                            ? uint64_t(ESM::Attribute::refIdToIndex(effect.mAttribute) + 1)
                            : !effect.mSkill.empty() ? uint64_t(ESM::Skill::refIdToIndex(effect.mSkill) + 9) : 0,
                        ordinal, attribution.kind, attribution.life,
                        (absorb >= 0 || absorbStat(effect.mEffectID)) && author < states.size() ? author + 1 : 0};
                    if (MWMechanics::equipmentMagicEffect(effect.mEffectID)
                        && (!equipmentMagic || !equipmentMagic(active, false))) return;
                    const size_t priorSize = effects.size();
                    effects.push_back(active);
                    for (size_t i = 0; i < states.size(); ++i) applyEffectStats(*states[i], content, {&active, 1}, i, 1.f, players);
                    if (sourceKind == 4 && spell && MWMechanics::Spells::hasCorprusEffect(spell)
                        && (magic->mData.mFlags & ESM::MagicEffect::AppliedOnce)
                        && effect.mEffectID != ESM::MagicEffect::Corprus)
                        applyCorprusOnce(victim, active, content, uncappedFatigue, effects, recipient, recipient < players.count);
                    if (!active.argument && !timedDamage(effect.mEffectID) && !timedRestore(effect.mEffectID)
                        && !disintegration)
                        victim.getMagicEffects().add(MWMechanics::EffectKey(effect.mEffectID), MWMechanics::EffectParam(magnitude));
                    if (drain >= 0) MWMechanics::adjustDynamicStatValue(victim, drain, -magnitude, true, false, &deathTime);
                    if (fortify >= 0)
                        MWMechanics::adjustDynamicStatValue(victim, fortify, magnitude, false, true, &deathTime);
                    if (effect.mEffectID == ESM::MagicEffect::FortifyMaximumMagicka)
                        victim.recalculateMagicka(content.get<ESM::GameSetting>().find(recipient < players.count ? "fPCbaseMagickaMult" : "fNPCbaseMagickaMult")->mValue.getFloat());
                    if (fortify >= 0 && !replaced.empty())
                    {
                        for (size_t i = priorSize; i > 0; --i)
                            if (sameRecast(effects[i - 1])) effects.erase(effects.begin() + ptrdiff_t(i - 1));
                        for (const auto& old : replaced) undoReplaced(old);
                    }
                }
                if (victim.getHealth().getCurrent() <= 0) result.deaths[recipient] = attribution;
            };
            for (size_t ordinal = 0; ordinal < plan.effects.size(); ++ordinal)
                if (plan.effects[ordinal].mRange == range)
                    apply(apply, plan.effects[ordinal], ordinals.empty() ? ordinal : ordinals[ordinal],
                        targetIndex, casterIndex, caster, true);
            for (size_t i = 0; i < states.size(); ++i) saveCombatStats(combat.actors[i], *states[i], effects, i);
            result.target = {target.getHealth().getCurrent() - prior[0], target.getMagicka().getCurrent() - prior[1],
                target.getFatigue().getCurrent() - prior[2]};
            return result;
        }

        std::string identity(const InventoryServiceBinding& binding, const MWWorld::ESMStore& content)
        {
            if (binding.mAreas.size() > MaxEquipmentCells)
                throw std::invalid_argument("Native cell domain exceeds its bound");
            std::set<CellId> cells;
            for (const auto& domain : binding.mAreas)
                if (!cells.insert(domain.mCell).second)
                    throw std::invalid_argument("Duplicate native cell mapping");
            if (!binding.mAreas.empty())
            {
                for (const auto& shared : binding.mContainers)
                    if (!cells.contains(shared.mCell))
                        throw std::invalid_argument("Shared inventory outside the bound cell domain");
            }
            if (binding.mTeleportDoors)
            {
                const size_t perCellLimit = binding.mDynamicCells ? 128u : 32u;
                if (binding.mAreas.empty() || binding.mTeleportDoors->size() > perCellLimit * binding.mAreas.size())
                    throw std::invalid_argument("Native teleport domain requires bound cells and doors");
                std::set<uint64_t> doors;
                for (const auto& door : *binding.mTeleportDoors)
                    if (!(door.mId >> 63) || !doors.insert(door.mId).second
                        || !cells.contains(door.mCell)
                        || (!binding.mDynamicCells && !cells.contains(door.mDestination.cell()))
                        || door.mDestination.cell() == door.mCell)
                        throw std::invalid_argument("Native teleport identity or cell mapping invalid");
            }
            if (binding.mPlayers.empty() || binding.mPlayers.size() > MaximumCanonicalPlayerEntities
                || binding.mActors.size() != binding.mPlayers.size()
                || (binding.mContainers.empty() && binding.mAreas.empty())
                || binding.mContainers.size() > (binding.mStreamExteriors ? MaxEquipmentContainers : 32))
                throw std::invalid_argument("Native inventory requires bounded players, containers and areas");
            std::set<PlayerId> distinctPlayers;
            uint64_t playerHash = 14695981039346656037ull;
            for (size_t i = 0; i < binding.mPlayers.size(); ++i)
            {
                if (!distinctPlayers.insert(binding.mPlayers[i]).second
                    || binding.mActors[i].mBaseInventory != binding.mActors[0].mBaseInventory)
                    throw std::invalid_argument("Native inventory requires distinct trusted players and one initialization mode");
                uint64_t v = binding.mPlayers[i].value();
                for (int b = 0; b < 8; ++b, v >>= 8)
                    playerHash = (playerHash ^ (v & 0xffu)) * 1099511628211ull;
            }
            std::set<ContainerId> ids;
            for (const auto& container : binding.mContainers)
                if (container.mBase.empty() || !ids.insert(container.mId).second)
                    throw std::invalid_argument("Native container base or identity invalid");
            std::vector<ActorSpawnSelection> selections;
            for (const auto& domain : binding.mAreas)
            {
                if (domain.mActorSpawns.size() > MaximumEquipmentSnapshotActors)
                    throw std::invalid_argument("Native cell spawn budget exceeded");
                for (const auto& spawn : domain.mActorSpawns)
                {
                    const auto owner = std::ranges::find_if(binding.mContainers,
                        [&](const auto& value) { return value.mId.value() == spawn.placement; });
                    if (spawn.record ? (owner == binding.mContainers.end() || owner->mCell != domain.mCell
                            || MWWorld::inventoryRecordId(owner->mBase) != spawn.record
                            || (content.find(owner->mBase) != ESM::NPC::sRecordId && content.find(owner->mBase) != ESM::Creature::sRecordId))
                        : owner != binding.mContainers.end())
                        throw std::invalid_argument("Native actor spawn owner mismatch");
                    selections.push_back({spawn.placement, spawn.record});
                }
            }
            std::ranges::sort(selections, {}, &ActorSpawnSelection::mPlacement);
            validateActorSpawns(selections);
            if (binding.mStreamExteriors ? (!binding.mActorSelections || *binding.mActorSelections != selections)
                    : (binding.mActorSelections || !selections.empty()))
                throw std::invalid_argument("Native actor spawn persistence binding mismatch");
            if (binding.mDynamicCells && binding.mActors[0].mBaseInventory)
                return "native-inventory-open-1/" + std::to_string(binding.mPlayers.size()) + "/"
                    + std::to_string(playerHash);
            if (binding.mActors[0].mBaseInventory)
                return "native-inventory-2/" + std::to_string(binding.mPlayers.size()) + "/"
                    + std::to_string(playerHash) + "/"
                    + std::to_string(binding.mContainers.empty() ? 0 : binding.mContainers.front().mId.value());
            if (binding.mActors[0].mShirt.empty()
                || std::ranges::any_of(binding.mActors, [&](const auto& value) { return value.mShirt != binding.mActors[0].mShirt; }))
                throw std::invalid_argument("Seeded inventory requires one shirt record");
            const auto* shirt = content.get<ESM::Clothing>().find(binding.mActors[0].mShirt);
            if (!shirt->mScript.empty() || !shirt->mEnchant.empty())
                throw std::invalid_argument("Seeded inventory supports a plain shirt only");
            return "native-inventory-1/" + std::to_string(binding.mPlayers.size()) + "/"
                + std::to_string(playerHash) + "/"
                + std::to_string(MWWorld::inventoryRecordId(binding.mActors[0].mShirt))
                + "/" + std::to_string(binding.mContainers.empty() ? 0 : binding.mContainers.front().mId.value());
        }
        std::vector<EquipmentContainerBinding> containers(const InventoryServiceBinding& binding)
        {
            if (binding.mContainers.size() > MaxEquipmentContainers)
                throw std::invalid_argument("Native container budget exceeded");
            std::vector<EquipmentContainerBinding> result;
            for (const auto& shared : binding.mContainers) result.push_back({shared.mBase, shared.mPlacement,
                bool(binding.mNavigatingActor) && DynamicActorOwnership::dynamic(shared.mId.value())});
            return result;
        }
        std::optional<std::vector<ESM::CellRef>> worldItems(const InventoryServiceBinding& binding)
        {
            if (binding.mAreas.empty()) return {};
            size_t count = 0;
            for (const auto& domain : binding.mAreas) count += domain.mPlacements.size();
            if (count > PlainEquipmentValues::MaxWorldItems)
                throw std::invalid_argument("Native world placement budget exceeded");
            std::vector<ESM::CellRef> result;
            for (const auto& domain : binding.mAreas)
            {
                uint64_t previous = 0;
                for (const auto& [id, ref] : domain.mPlacements)
                {
                    if (!id || id <= previous) throw std::invalid_argument("Native world identities not sorted");
                    previous = id;
                    result.push_back(ref);
                }
            }
            return result;
        }
        std::optional<EquipmentSessionValues::WorldCells> worldCells(const InventoryServiceBinding& binding)
        {
            if (!binding.mStreamExteriors) return {};
            if (binding.mAreas.empty()) throw std::invalid_argument("Streaming domain requires bound areas");
            EquipmentSessionValues::WorldCells result;
            uint32_t index = 0;
            for (const auto& domain : binding.mAreas)
            {
                for (const auto& [id, ref] : domain.mPlacements)
                    if (!result.emplace(ref.mRefNum, index).second)
                        throw std::invalid_argument("Duplicate world placement across cells");
                ++index;
            }
            return result;
        }
        Position3 worldPosition(const ESM::CellRef& ref)
        {
            return Position3(std::llround(double(ref.mPos.pos[0]) * 1024),
                std::llround(double(ref.mPos.pos[1]) * 1024), std::llround(double(ref.mPos.pos[2]) * 1024));
        }
        ItemStackId wireId(ESM::RefNum id)
        {
            return ItemStackId::fromValue((uint64_t(std::bit_cast<uint32_t>(id.mContentFile)) << 32) | id.mIndex).value();
        }
        ItemStackId worldId(ESM::RefNum ref, const InventoryServiceBinding::WorldItems& domain)
        {
            if (!ref.hasContentFile()) return wireId(ref);
            for (const auto& [id, placed] : domain.mPlacements)
                if (placed.mRefNum == ref) return ItemStackId::fromValue(id).value();
            throw std::invalid_argument("World reference outside the bound placement domain");
        }
        InventoryInstanceId nativeId(ItemStackId id)
        {
            return { uint32_t(id.value()), std::bit_cast<int32_t>(uint32_t(id.value() >> 32)) };
        }
        std::vector<CanonicalItemStack> stacks(const MWWorld::PlainEquipmentValues& values,
            const std::map<ESM::RefId, ItemPrototypeId>& items, const MWWorld::ESMStore& content,
            const InventoryServiceBinding::WorldItems* world)
        {
            std::vector<CanonicalItemStack> result;
            result.reserve(values.mObjects.size());
            for (const auto& object : values.mObjects)
            {
                const auto count = object.mRef.mCount;
                if (count == 0) continue; // Dormant IDs remain engine-owned and durable.
                if (count == std::numeric_limits<int32_t>::min())
                    throw std::invalid_argument("Native inventory fields cannot be projected losslessly");
                const auto id = items.at(object.mRef.mRefID);
                MWWorld::ManualRef ref(content, object.mRef.mRefID);
                const auto& ptr = ref.getPtr();
                ptr.getCellRef() = MWWorld::CellRef(object.mRef);
                const auto& cls = ptr.getClass();
                const uint32_t condition = cls.hasItemHealth(ptr) ? uint32_t(cls.getItemHealth(ptr)) : 0;
                const auto charge = ptr.getCellRef().getEnchantmentCharge();
                std::optional<ActorPrototypeId> soul;
                if (!object.mRef.mSoul.empty())
                {
                    content.get<ESM::Creature>().find(object.mRef.mSoul);
                    soul = ActorPrototypeId::fromValue(MWWorld::inventoryRecordId(object.mRef.mSoul)).value();
                }
                // Native record IDs carry the exact engine charge bit patterns,
                // including the untouched -1 sentinel and fractional light time.
                const bool native = id.value() == MWWorld::inventoryRecordId(object.mRef.mRefID);
                result.push_back({ world ? worldId(object.mRef.mRefNum, *world) : wireId(object.mRef.mRefNum), id, uint32_t(std::abs(count)),
                    native ? std::bit_cast<uint32_t>(object.mRef.mChargeInt) : condition,
                    native ? std::bit_cast<uint32_t>(charge) : 0, soul });
            }
            std::ranges::sort(result, {}, &CanonicalItemStack::stackId);
            return result;
        }

        std::variant<PlayerId, ActorId> wireCaster(ActorCasterIdentity caster)
        {
            if (caster.kind == 2) return ActorId::fromValue(caster.id).value();
            return PlayerId::fromValue(caster.id).value();
        }

        bool playerTravelEffects(const PreparedInstantEffects& effects)
        {
            // Every Self-only plan follows its player in any bound cell. The
            // selected NPC's simulation cell is not a spell eligibility rule.
            return effects.onlyRange(ESM::RT_Self);
        }

        std::vector<PersonalScripts::ItemBalance> extractPersonalPlayerItems(const PlainEquipmentValues& values,
            const MWWorld::ESMStore& store,
            std::span<const PersonalScripts::Prepared::StagedItemTransfer> pending, uint64_t character)
        {
            std::vector<PersonalScripts::ItemBalance> result;
            for (const auto& object : values.mObjects)
            {
                if (object.mRef.mCount <= 0) continue;
                const auto record = MWWorld::inventoryItemRecord(store, object.mRef.mRefID);
                if (!record.mScript.empty() && !MWWorld::requiresQuestItemAcquisition(record)) continue;
                auto found = std::ranges::find(result, object.mRef.mRefID, &PersonalScripts::ItemBalance::item);
                if (found == result.end())
                {
                    if (result.size() >= PersonalScripts::MaximumTrackedItemsPerStory
                        || object.mRef.mCount > PersonalScripts::MaximumItemTransferCount)
                        throw std::invalid_argument("Player inventory exceeds personal script item bounds");
                    result.push_back({object.mRef.mRefID, object.mRef.mCount});
                }
                else
                {
                    if (found->count > PersonalScripts::MaximumItemTransferCount - object.mRef.mCount)
                        throw std::invalid_argument("Player inventory item count exceeds personal script bounds");
                    found->count += object.mRef.mCount;
                }
            }
            for (const auto& transfer : pending)
            {
                if (!transfer.receipt.playerTarget || transfer.character != character) continue;
                auto found = std::ranges::find(result, transfer.receipt.item, &PersonalScripts::ItemBalance::item);
                if (transfer.receipt.addition)
                {
                    if (found == result.end())
                    {
                        if (result.size() >= PersonalScripts::MaximumTrackedItemsPerStory)
                            throw std::invalid_argument("Pending personal item additions exceed bounds");
                        result.push_back({transfer.receipt.item, transfer.receipt.count});
                    }
                    else
                    {
                        if (found->count > PersonalScripts::MaximumItemTransferCount - transfer.receipt.count)
                            throw std::invalid_argument("Pending personal item count exceeds bounds");
                        found->count += transfer.receipt.count;
                    }
                }
                else
                {
                    if (found == result.end() || found->count < transfer.receipt.count)
                        throw std::invalid_argument("Pending personal item removal exceeds balance");
                    found->count -= transfer.receipt.count;
                    if (found->count == 0) result.erase(found);
                }
            }
            return result;
        }

        std::vector<size_t> stagePersonalItemTransfers(EquipmentSessionValues& values, const MWWorld::ESMStore& store,
            std::span<const PlayerId> players,
            std::span<const PersonalScripts::Prepared::StagedItemTransfer> transfers,
            std::shared_ptr<const MWWorld::EquipmentScriptLocals> scriptLocals)
        {
            std::vector<size_t> owners;
            auto counter = values.mActors[0].mLastGenerated;
            for (const auto& transfer : transfers)
            {
                if (!transfer.receipt.playerTarget) continue;
                const auto found = std::ranges::find_if(players, [&](PlayerId p) { return p.value() == transfer.character; });
                if (found == players.end())
                    throw std::invalid_argument("Personal item transfer character unbound");
                const size_t owner = size_t(found - players.begin());
                if (std::ranges::find(owners, owner) == owners.end()) owners.push_back(owner);
                auto& saved = values.mActors[owner];
                const auto info = MWWorld::inventoryItemRecord(store, transfer.receipt.item);
                const bool foreignQuestItem = transfer.receipt.sourceKind == 4
                    && MWWorld::requiresQuestItemAcquisition(info);
                if ((!info.mScript.empty() && !(MWWorld::requiresQuestItemAcquisition(info)
                        && (!transfer.receipt.addition || transfer.acquiredItem || foreignQuestItem)))
                    || transfer.receipt.count <= 0
                    || transfer.receipt.count > PersonalScripts::MaximumItemTransferCount)
                    throw std::invalid_argument("Personal item transfer record or count invalid");
                if (transfer.receipt.addition)
                {
                    auto existing = saved.mObjects.end();
                    if (!transfer.acquiredItem && !foreignQuestItem && (info.mSlots.mFirst < 0 || info.mSlots.mStack))
                        existing = std::ranges::find_if(saved.mObjects, [&](const auto& obj) {
                            return obj.mRef.mRefID == transfer.receipt.item && obj.mRef.mCount > 0
                                && obj.mRef.mChargeInt == -1 && obj.mRef.mEnchantmentCharge == -1.f
                                && obj.mRef.mSoul.empty() && obj.mLocals.mVariables.empty()
                                && std::ranges::find(saved.mSlots, obj.mRef.mRefNum) == saved.mSlots.end()
                                && saved.mSelected != obj.mRef.mRefNum;
                        });
                    if (existing != saved.mObjects.end())
                    {
                        if (existing->mRef.mCount > INT32_MAX - transfer.receipt.count)
                            throw std::invalid_argument("Personal item stack count overflow");
                        existing->mRef.mCount += transfer.receipt.count;
                    }
                    else
                    {
                        if (saved.mObjects.size() >= PlainEquipmentValues::MaxItems || counter.mIndex == UINT32_MAX
                            || counter.mContentFile != -1)
                            throw std::invalid_argument("Personal item addition exceeds inventory capacity");
                        ESM::ObjectState object;
                        object.blank();
                        if (transfer.acquiredItem)
                        {
                            if (transfer.receipt.sourceKind != 3 || transfer.acquiredItem->mRef.mRefID != transfer.receipt.item
                                || transfer.acquiredItem->mRef.mCount != transfer.receipt.count)
                                throw std::invalid_argument("Quest acquisition state differs from receipt");
                            object = *transfer.acquiredItem;
                        }
                        else if (foreignQuestItem && !info.mScript.empty())
                        {
                            if (!scriptLocals)
                                throw std::invalid_argument("Foreign quest item lacks script local declarations");
                            const auto& declarations = scriptLocals->declarations(store, info.mScript);
                            for (char type : { 's', 'l', 'f' })
                                for (const auto& name : declarations.get(type))
                                {
                                    ESM::Variant value;
                                    if (type == 'f') { value.setType(ESM::VT_Float); value.setFloat(0.f); }
                                    else { value.setType(ESM::VT_Int); value.setInteger(0); }
                                    object.mLocals.mVariables.emplace_back(name, value);
                                }
                            object.mHasLocals = 1;
                        }
                        object.mRef.mRefID = transfer.receipt.item;
                        object.mRef.mRefNum = {++counter.mIndex, -1};
                        object.mRef.mCount = transfer.receipt.count;
                        object.mEnabled = 1;
                        object.mHasCustomState = false;
                        saved.mObjects.push_back(std::move(object));
                    }
                }
                else
                {
                    int remaining = transfer.receipt.count;
                    for (const bool allowEquipped : {false, true})
                    {
                        for (auto& obj : saved.mObjects)
                        {
                            if (remaining <= 0) break;
                            if (obj.mRef.mRefID != transfer.receipt.item || obj.mRef.mCount <= 0) continue;
                            const bool equipped
                                = std::ranges::find(saved.mSlots, obj.mRef.mRefNum) != saved.mSlots.end();
                            if (equipped != allowEquipped) continue;
                            const int take = std::min(remaining, obj.mRef.mCount);
                            obj.mRef.mCount -= take;
                            remaining -= take;
                            if (obj.mRef.mCount == 0)
                            {
                                for (auto& slot : saved.mSlots)
                                    if (slot == obj.mRef.mRefNum) slot = {};
                                if (saved.mSelected == obj.mRef.mRefNum) saved.mSelected = {};
                            }
                        }
                    }
                    if (remaining != 0)
                        throw std::invalid_argument("Personal item removal exceeds player inventory");
                    std::erase_if(saved.mObjects, [](const auto& obj) { return obj.mRef.mCount <= 0; });
                }
            }
            if (!owners.empty())
            {
                for (auto& actor : values.mActors) actor.mLastGenerated = counter;
                for (auto& container : values.mContainers) container.mLastGenerated = counter;
                if (values.mWorldItems) values.mWorldItems->mLastGenerated = counter;
                for (const size_t owner : owners)
                {
                    auto restored = RestoredPlainEquipment::restore(
                        values.mActors[owner], store, values.mActors[owner].mActor, scriptLocals);
                    restored.exportValues(values.mActors[owner]);
                }
            }
            return owners;
        }

        bool commitPersonalPartyChange(const PersonalScripts::Prepared& prepared, InventoryServiceBinding& binding,
            std::optional<PersonalScripts::State>& currentState, EquipmentBytes& currentPersonalImage,
            EquipmentBytes& currentActorImage, bool& failedClosed, const NativeInventoryCommit& persist,
            const std::function<std::vector<SavedPersonalStory>(const PersonalScripts::State&)>& collectSparse)
        {
            if (prepared.result.outcome != SharedWorldScript::Outcome::Committed || !prepared.result.executed
                || !binding.mPersonalScripts || !currentState || failedClosed)
                return false;
            try
            {
                auto sealed = isSparseWorldSave(currentActorImage) && collectSparse
                    ? replaceSparseWorldPersonalStories(currentActorImage, collectSparse(prepared.state))
                    : replaceActorCampaignPersonalScripts(currentActorImage, prepared.image);
                const auto outcome = persist(std::as_bytes(std::span(sealed)));
                if (outcome == CanonicalDurabilityResult::Failed)
                {
                    failedClosed = true;
                    return false;
                }
                if (outcome != CanonicalDurabilityResult::Committed)
                    return false;
                *currentState = prepared.state;
                currentPersonalImage = prepared.image;
                currentActorImage = std::move(sealed);
                return true;
            }
            catch (...)
            {
                failedClosed = true;
                return false;
            }
        }

    }

    void bindCharacterResources(InventoryServiceBinding& binding, size_t index,
        std::shared_ptr<const ESM::NPC> body)
    {
        if (index >= binding.mPlayers.size() || binding.mActors.size() != binding.mPlayers.size()
            || binding.mCharacterResources.size() != binding.mPlayers.size()
            || binding.mPlayerCasts.size() != binding.mPlayers.size()
            || binding.mPlayerMelee.size() != binding.mPlayers.size()
            || !body || !binding.mNavigatingActor || !binding.mBoundHits
            || index >= binding.mBoundHits->size())
            throw std::invalid_argument("Character resource services unavailable");
        auto scene = binding.mNavigatingActor;
        auto resources = scene;
        std::vector<DynamicActorBody> actors;
        for (const auto& actor : binding.mDynamicActors.bodies) actors.push_back(actor.collision);
        if (!resources->loaded())
            resources = binding.mCreateActorSet(actors);
        auto hits = resources->bindHitAnimations(body->mId, true, body.get());
        auto casts = resources->bindCastAnimations(body->mId, body.get());
        std::map<std::pair<ESM::RefId, std::string>, MeleeAnimation> cache;
        std::string identity = hits.resourceIdentity + casts.resourceIdentity;
        for (const auto* direction : {"chop", "slash", "thrust"})
        {
            auto clip = resources->bindWeaponMeleeAnimation(body->mId, nullptr, direction, body.get());
            identity += clip.identity();
            cache.emplace(std::pair{ESM::RefId{}, std::string(direction)}, std::move(clip));
        }
        if (identity.empty() || identity.size() > 32768)
            throw std::invalid_argument("Character resource identity exceeds bound");
        binding.mCharacterResources[index] = std::move(identity);
        (*binding.mBoundHits)[index] = std::move(hits);
        binding.mPlayerCasts[index] = std::move(casts);
        binding.mActors[index].mCharacterBody = body;
        binding.mPlayerMelee[index] = [scene, body = std::move(body), bows = true,
            ranged = true, create = binding.mCreateActorSet,
            actors = std::move(actors), cache = std::move(cache)]
            (const ESM::Weapon* weapon, std::string_view direction) mutable {
            const auto key = std::pair{weapon ? weapon->mId : ESM::RefId{},
                weapon && ((bows && weapon->mData.mType == ESM::Weapon::MarksmanBow)
                    || (ranged && (weapon->mData.mType == ESM::Weapon::MarksmanCrossbow
                        || weapon->mData.mType == ESM::Weapon::MarksmanThrown)))
                    ? std::string("shoot") : std::string(direction.empty() ? std::string_view("chop") : direction)};
            if (const auto found = cache.find(key); found != cache.end()) return found->second;
            if (cache.size() >= 3 * (PlainEquipmentValues::MaxItems + 1))
                throw std::invalid_argument("Character weapon resource cache exceeds bound");
            const auto resources = scene->loaded() ? scene : create(actors);
            return cache.emplace(key, resources->bindWeaponMeleeAnimation(body->mId, weapon, key.second, body.get())).first->second;
        };
    }


}
