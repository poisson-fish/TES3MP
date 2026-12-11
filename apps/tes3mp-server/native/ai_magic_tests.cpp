#include "ai_magic.hpp"
#include "actor_ai.hpp"
#include <tes3mp/test_support/test_runner.hpp>
#include <apps/openmw/mwmechanics/spells.hpp>
#include "loadout.hpp"
#include <apps/openmw/mwmechanics/combat.hpp>
#include <apps/openmw/mwmechanics/airating.hpp>
#include <apps/openmw/mwmechanics/spellresistance.hpp>
#include <apps/openmw/mwmechanics/spelleffects.hpp>
#include <apps/openmw/mwmechanics/weaponpriority.hpp>
#include <apps/openmw/mwmechanics/meleestate.hpp>
#include <apps/openmw/mwmechanics/crimeresult.hpp>
#include <components/esm3/loadweap.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwmechanics/spellpriority.hpp>
#include <apps/openmw/mwmechanics/spellutil.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadalch.hpp>
#include <components/misc/rng.hpp>
#include <apps/openmw/mwworld/timestamp.hpp>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace
{
    using namespace TES3MP::Native;
    void require(bool value, const char* message)
    { if (!value) throw std::runtime_error(message); }
    void near(float value, float expected, const char* message)
    { require(std::isfinite(value) && std::abs(value - expected) < .0001f, message); }
    ESM::RefId id(std::string_view name) { return ESM::RefId::stringRefId(name); }
    void setting(MWWorld::ESMStore& store, const char* name, float value)
    {
        ESM::GameSetting record;
        record.blank(); record.mId = id(name); record.mValue.setType(ESM::VT_Float);
        record.mValue.setFloat(value);
        if (store.get<ESM::GameSetting>().search(record.mId)) store.overrideRecord(record);
        else store.insertStatic(record);
    }
    void content(MWWorld::ESMStore& store)
    {
        for (int i = 0; i < ESM::Attribute::Length; ++i)
        {
            ESM::Attribute attribute;
            attribute.mId = *ESM::Attribute::indexToRefId(i).getIf<ESM::StringRefId>();
            store.insertStatic(attribute);
        }
        for (int i = 0; i < ESM::Skill::Length; ++i)
        {
            ESM::Skill skill;
            skill.blank(); skill.mId = *ESM::Skill::indexToRefId(i).getIf<ESM::StringRefId>();
            store.insertStatic(skill);
        }
        setting(store, "fFatigueBase", 1.25f); setting(store, "fFatigueMult", .5f);
        setting(store, "fEffectCostMult", 1.f);
        setting(store, "fAIMagicSpellMult", 2.f); setting(store, "fAIRangeMagicSpellMult", 3.f);
        for (const auto effect : {ESM::MagicEffect::DamageHealth, ESM::MagicEffect::RestoreHealth,
                ESM::MagicEffect::RestoreMagicka, ESM::MagicEffect::RestoreFatigue,
                ESM::MagicEffect::FireDamage, ESM::MagicEffect::FrostDamage,
                ESM::MagicEffect::ResistMagicka, ESM::MagicEffect::WeaknessToFire,
                ESM::MagicEffect::Corprus, ESM::MagicEffect::Vampirism,
                ESM::MagicEffect::CureCorprusDisease, ESM::MagicEffect::SunDamage,
                ESM::MagicEffect::ResistCorprusDisease, ESM::MagicEffect::WeaknessToCorprusDisease})
        {
            ESM::MagicEffect record;
            record.blank(); record.mId = effect; record.mData.mSchool = ESM::Skill::Destruction;
            record.mData.mBaseCost = 10.f;
            record.mData.mFlags = effect == ESM::MagicEffect::DamageHealth
                    || effect == ESM::MagicEffect::FireDamage || effect == ESM::MagicEffect::FrostDamage
                    || effect == ESM::MagicEffect::WeaknessToFire ? ESM::MagicEffect::Harmful : 0;
            if (effect == ESM::MagicEffect::CureCorprusDisease)
                record.mData.mFlags = ESM::MagicEffect::NoMagnitude | ESM::MagicEffect::NoDuration;
            store.insertStatic(record);
        }
    }
    void initialize(MWMechanics::NpcStats& stats)
    {
        for (int i = 0; i < ESM::Attribute::Length; ++i)
        {
            MWMechanics::AttributeValue value; value.setBase(40.f);
            stats.setAttribute(ESM::Attribute::indexToRefId(i), value, 1.f);
        }
        for (int i = 0; i < ESM::Skill::Length; ++i)
            stats.getSkill(ESM::Skill::indexToRefId(i)).setBase(100.f);
        stats.setHealth(MWMechanics::DynamicStat<float>(100.f));
        stats.setMagicka(MWMechanics::DynamicStat<float>(100.f));
        stats.setFatigue(MWMechanics::DynamicStat<float>(100.f));
    }
    ESM::Spell spell(std::string_view name, ESM::RefId effect, int range, int magnitude = 10)
    {
        ESM::Spell result; result.blank(); result.mId = id(name);
        result.mData.mType = ESM::Spell::ST_Spell; result.mData.mCost = 5;
        result.mData.mFlags = ESM::Spell::F_Always;
        ESM::IndexedENAMstruct entry{};
        entry.mData.mEffectID = effect; entry.mData.mRange = range;
        entry.mData.mDuration = 1; entry.mData.mMagnMin = entry.mData.mMagnMax = magnitude;
        result.mEffects.mList.push_back(entry);
        return result;
    }
    void conditionRules()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), victim(store); initialize(caster); initialize(victim);
        for (bool poison : {true, false})
        {
            const auto cure = poison ? ESM::MagicEffect::CurePoison : ESM::MagicEffect::CureParalyzation;
            require(MWMechanics::curedEffect(cure) == (poison ? ESM::MagicEffect::Poison : ESM::MagicEffect::Paralyze),
                "Cure mapping changed");
            ESM::MagicEffect magic; magic.blank(); magic.mId = cure;
            magic.mData.mSchool = ESM::Skill::Restoration; magic.mData.mBaseCost = 1.f;
            magic.mData.mFlags = ESM::MagicEffect::NoDuration | ESM::MagicEffect::NoMagnitude;
            store.insertStatic(magic);
            auto source = spell("cure", cure, ESM::RT_Self, 0);
            source.mEffects.mList.front().mData.mDuration = 0;
            require(bool(prepareInstantSpell(source, store)),
                "Cure admission rejected stock zero magnitude/duration");
            AiMagicContext context{caster, &victim};
            const std::array sources{AiMagicSpell{&source}};
            require(!prepareAiMagicCast(context, sources, {}, store), "AI selected unnecessary cure");
            context.selfCures[poison ? 0 : 1] = 2;
            require(bool(prepareAiMagicCast(context, sources, {}, store)), "AI did not select useful cure");
            near(MWMechanics::rateCureEffect(2), 2002.f, "Stock cure priority changed");
        }
        require(MWMechanics::curedEffect(ESM::MagicEffect::Dispel).empty(), "Dispel treated as effect cure");
        for (int family = 0; family < 3; ++family)
        {
            auto disease = spell("disease", ESM::MagicEffect::DamageHealth, ESM::RT_Self);
            disease.mData.mType = family == 0 ? ESM::Spell::ST_Disease : ESM::Spell::ST_Blight;
            if (family == 2) disease.mEffects.mList.front().mData.mEffectID = ESM::MagicEffect::Corprus;
            const auto resistance = family == 0 ? ESM::MagicEffect::ResistCommonDisease
                : family == 1 ? ESM::MagicEffect::ResistBlightDisease : ESM::MagicEffect::ResistCorprusDisease;
            const auto weakness = family == 0 ? ESM::MagicEffect::WeaknessToCommonDisease
                : family == 1 ? ESM::MagicEffect::WeaknessToBlightDisease : ESM::MagicEffect::WeaknessToCorprusDisease;
            MWMechanics::MagicEffects effects;
            effects.add(MWMechanics::EffectKey(ESM::MagicEffect::ResistMagicka), MWMechanics::EffectParam(100.f));
            near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), 1.f, "General magic resistance affected disease contact");
            effects.add(MWMechanics::EffectKey(resistance), MWMechanics::EffectParam(100.f));
            near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), 0.f, "Disease immunity failed");
            effects.add(MWMechanics::EffectKey(weakness), MWMechanics::EffectParam(50.f));
            near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), .5f, "Disease weakness did not offset resistance");
            effects.add(MWMechanics::EffectKey(weakness), MWMechanics::EffectParam(200.f));
            near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), 2.5f, "Stock disease susceptibility was clamped");
            if (family == 2)
            {
                disease.mData.mType = ESM::Spell::ST_Disease;
                near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), 2.5f, "Corprus did not override common disease type");
            }
            effects.add(MWMechanics::EffectKey(resistance), MWMechanics::EffectParam(300.f));
            near(*MWMechanics::getDiseaseContactMultiplier(disease, effects), -.5f, "Stock disease over-resistance was clamped");
            require(!prepareInstantSpell(disease, store), "Unowned disease lifecycle admitted as a cast");
        }
        for (const auto [type, cure] : {std::pair{ESM::Spell::ST_Disease, ESM::MagicEffect::CureCommonDisease},
                {ESM::Spell::ST_Blight, ESM::MagicEffect::CureBlightDisease}, {ESM::Spell::ST_Curse, ESM::MagicEffect::RemoveCurse}})
        {
            auto condition = spell("persistent", ESM::MagicEffect::DamageHealth, ESM::RT_Target);
            condition.mData.mType = type;
            require(MWMechanics::Spells::isRemovedByCure(condition, cure), "Whole-source cure rejected matching type");
            require(!MWMechanics::Spells::isRemovedByCure(condition, ESM::MagicEffect::CurePoison), "Selective cure removed source");
            const auto plan = preparePersistentEffects(condition, store);
            require(plan && plan->hasRange(ESM::RT_Target), "Persistent source lost range/ordinal filtering");
            condition.mEffects.mList.front().mData.mEffectID = ESM::MagicEffect::Corprus;
            require(!preparePersistentEffects(condition, store), "Non-self Corprus admitted");
            condition.mEffects.mList.front().mData.mRange = ESM::RT_Self;
            require(bool(preparePersistentEffects(condition, store, true)), "Special Corprus source rejected");
            if (type == ESM::Spell::ST_Blight)
                require(!MWMechanics::Spells::isRemovedByCure(condition, cure), "Blight cure removed Corprus membership");
            condition.mEffects.mList.front().mData.mEffectID = ESM::MagicEffect::Vampirism;
            require(bool(preparePersistentEffects(condition, store, true)), "Special Vampirism source rejected");
            condition.mEffects.mList.resize(MaximumNativeMagicSourceEffects + 1);
            require(!preparePersistentEffects(condition, store), "Oversized persistent source admitted");
        }
        {
            ESM::MagicEffect burden; burden.blank(); burden.mId = ESM::MagicEffect::Burden;
            burden.mData.mFlags = ESM::MagicEffect::Harmful; store.insertStatic(burden);
            auto curse = spell("burden_curse", ESM::MagicEffect::Burden, ESM::RT_Self);
            curse.mData.mType = ESM::Spell::ST_Curse;
            const auto plan = preparePersistentEffects(curse, store);
            require(plan && plan->effects.size() == 1
                && plan->effects.front().mEffectID == ESM::MagicEffect::Burden,
                "Persistent movement effect (Burden) rejected");
        }
        const auto ordinary = spell("ordinary", ESM::MagicEffect::DamageHealth, ESM::RT_Self);
        require(!MWMechanics::getDiseaseContactMultiplier(ordinary, caster.getMagicEffects()), "Ordinary spell became contagious");
        auto cure = ordinary; cure.mEffects.mList.front().mData.mEffectID = ESM::MagicEffect::CureCorprusDisease;
        cure.mEffects.mList.front().mData.mMagnMin = cure.mEffects.mList.front().mData.mMagnMax = 0;
        cure.mEffects.mList.front().mData.mDuration = 0;
        require(bool(prepareInstantSpell(cure, store)), "Corprus cure rejected");
        for (const auto effect : {ESM::MagicEffect::ResistCorprusDisease,
                ESM::MagicEffect::WeaknessToCorprusDisease, ESM::MagicEffect::SunDamage})
        {
            auto cast = spell("special", effect, ESM::RT_Self);
            require(bool(prepareInstantSpell(cast, store)), "Special condition effect rejected");
        }
    }

    void expandedEffects()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), victim(store); initialize(caster); initialize(victim);
        for (const auto id : {ESM::MagicEffect::Reflect, ESM::MagicEffect::SpellAbsorption,
                ESM::MagicEffect::Paralyze, ESM::MagicEffect::ResistParalysis, ESM::MagicEffect::Dispel,
                ESM::MagicEffect::DrainHealth, ESM::MagicEffect::DrainMagicka, ESM::MagicEffect::DrainFatigue,
                ESM::MagicEffect::AbsorbHealth, ESM::MagicEffect::AbsorbMagicka, ESM::MagicEffect::AbsorbFatigue,
                ESM::MagicEffect::AbsorbAttribute, ESM::MagicEffect::AbsorbSkill})
        {
            ESM::MagicEffect effect; effect.blank(); effect.mId = id;
            effect.mData.mSchool = ESM::Skill::Mysticism; effect.mData.mBaseCost = 1.f;
            const bool defense = id == ESM::MagicEffect::Reflect || id == ESM::MagicEffect::SpellAbsorption
                || id == ESM::MagicEffect::ResistParalysis || id == ESM::MagicEffect::Dispel;
            effect.mData.mFlags = defense ? 0 : ESM::MagicEffect::Harmful;
            if (id == ESM::MagicEffect::Paralyze) effect.mData.mFlags |= ESM::MagicEffect::NoMagnitude;
            if (id == ESM::MagicEffect::Dispel) effect.mData.mFlags |= ESM::MagicEffect::NoDuration;
            if (id == ESM::MagicEffect::AbsorbAttribute) effect.mData.mFlags |= ESM::MagicEffect::TargetAttribute;
            if (id == ESM::MagicEffect::AbsorbSkill) effect.mData.mFlags |= ESM::MagicEffect::TargetSkill;
            store.insertStatic(effect);
            auto record = spell("expanded", id, defense ? ESM::RT_Self : ESM::RT_Touch, id == ESM::MagicEffect::Paralyze ? 0 : 10);
            auto& entry = record.mEffects.mList[0].mData;
            if (id == ESM::MagicEffect::Dispel) entry.mDuration = 0;
            if (id == ESM::MagicEffect::AbsorbAttribute) entry.mAttribute = ESM::Attribute::Strength;
            if (id == ESM::MagicEffect::AbsorbSkill) entry.mSkill = ESM::Skill::ShortBlade;
            require(bool(prepareInstantSpell(record, store)), "Expanded spell not prepared");
            AiMagicContext context{caster, &victim};
            context.selfDispel = {0, 3};
            const std::array spells{AiMagicSpell{&record}};
            require(bool(prepareAiMagicCast(context, spells, {}, store)) == (!defense || id == ESM::MagicEffect::Dispel),
                ("Expanded NPC rating differs from stock: " + id.toDebugString()).c_str());
            if (id == ESM::MagicEffect::Paralyze)
            {
                caster.getMagicEffects().add(MWMechanics::EffectKey(id), MWMechanics::EffectParam(1.f));
                require(!prepareAiMagicCast(context, spells, {}, store), "Paralyzed NPC selected a spell");
                caster.getMagicEffects().add(MWMechanics::EffectKey(id), MWMechanics::EffectParam(-1.f));
            }
        }
        Misc::Rng::Generator rng{17}, unchanged{17};
        require(MWMechanics::rollEffectProtection(ESM::MagicEffect::Reflect, 100.f, false, false, rng)
            == MWMechanics::EffectProtection::None && Misc::Rng::serialize(rng) == Misc::Rng::serialize(unchanged),
            "Disabled protection consumed RNG");
        require(MWMechanics::rollEffectProtection(ESM::MagicEffect::Reflect, 100.f, true, true, rng)
            == MWMechanics::EffectProtection::Reflect, "Full reflection failed");
        require(MWMechanics::rollEffectProtection(ESM::MagicEffect::SpellAbsorption, 100.f, true, true, rng)
            == MWMechanics::EffectProtection::Absorb, "Full absorption failed");
        require(!MWMechanics::rollDispel(0.f, rng) && MWMechanics::rollDispel(100.f, rng), "Dispel boundary changed");
        for (int stat = 0; stat < 3; ++stat)
        {
            auto value = victim.getDynamic(stat); value.setCurrent(2.f); victim.setDynamic(stat, value);
            value = caster.getDynamic(stat); value.setCurrent(50.f); caster.setDynamic(stat, value);
            const MWWorld::TimeStamp deathTime{};
            MWMechanics::absorbDynamicStat(victim, &caster, stat, 10.f, &deathTime);
            near(victim.getDynamic(stat).getCurrent(), 0.f, "Absorb exceeded target floor");
            near(caster.getDynamic(stat).getCurrent(), 60.f, "Absorb did not credit full stock magnitude");
        }
    }

    void statDrains()
    {
        MWWorld::ESMStore store; content(store);
        setting(store, "fNPCbaseMagickaMult", 2.f);
        MWMechanics::NpcStats caster(store), victim(store); initialize(caster); initialize(victim);
        for (const bool attribute : {true, false})
        {
            const auto effect = attribute ? ESM::MagicEffect::DrainAttribute : ESM::MagicEffect::DrainSkill;
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mFlags = ESM::MagicEffect::Harmful | ESM::MagicEffect::AppliedOnce;
            record.mData.mSchool = ESM::Skill::Destruction; record.mData.mBaseCost = 1.f;
            store.insertStatic(record);
            auto source = spell("drain", effect, ESM::RT_Touch, 30);
            auto& entry = source.mEffects.mList.front().mData;
            if (attribute) entry.mAttribute = ESM::Attribute::Strength;
            else entry.mSkill = ESM::Skill::ShortBlade;
            require(bool(prepareInstantSpell(source, store)), "Timed drain rejected");
            const std::array spells{AiMagicSpell{&source}};
            require(bool(prepareAiMagicCast({caster, &victim}, spells, {}, store)), "NPC failed to select drain");
            ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = effect;
            enchantment.mData.mCost = 1; enchantment.mData.mCharge = 20;
            enchantment.mEffects = source.mEffects;
            for (const int type : {ESM::Enchantment::WhenUsed, ESM::Enchantment::WhenStrikes, ESM::Enchantment::CastOnce})
            {
                enchantment.mData.mType = type;
                require(bool(prepareEnchantmentCast(enchantment, caster, -1.f, store, true)), "Drain enchantment rejected");
            }
            enchantment.mData.mType = ESM::Enchantment::WhenUsed; store.insertStatic(enchantment);
            const std::array items{AiMagicItem{{1, -1}, enchantment.mId, -1.f, true}};
            require(bool(prepareAiMagicCast({caster, &victim}, {}, items, store)), "NPC failed to select drain item");
            entry.mDuration = -1;
            require(!prepareInstantSpell(source, store, true), "Negative-duration drain admitted");
            entry.mDuration = 1;
            entry.mAttribute = {}; entry.mSkill = {};
            require(!prepareInstantSpell(source, store, true), "Drain with missing argument accepted");
            if (attribute) entry.mSkill = ESM::Skill::ShortBlade;
            else entry.mAttribute = ESM::Attribute::Strength;
            require(!prepareInstantSpell(source, store, true), "Drain with wrong argument kind accepted");
        }
        // Drain may exceed a stat's modified value; expiry must retain earlier damage.
        MWMechanics::modifyAttributeDamage(victim, ESM::Attribute::Strength, 7.f, 2.f);
        MWMechanics::modifyAttributeDamage(victim, ESM::Attribute::Strength, 90.f, 2.f);
        near(victim.getAttribute(ESM::Attribute::Strength).getModified(), 0, "Drain did not floor attribute");
        MWMechanics::modifyAttributeDamage(victim, ESM::Attribute::Strength, -90.f, 2.f);
        near(victim.getAttribute(ESM::Attribute::Strength).getModified(), 33, "Drain expiry erased attribute damage");
        MWMechanics::modifySkillDamage(victim, ESM::Skill::ShortBlade, 9.f);
        MWMechanics::modifySkillDamage(victim, ESM::Skill::ShortBlade, 120.f);
        near(victim.getSkill(ESM::Skill::ShortBlade).getModified(), 0, "Drain did not floor skill");
        MWMechanics::modifySkillDamage(victim, ESM::Skill::ShortBlade, -120.f);
        near(victim.getSkill(ESM::Skill::ShortBlade).getModified(), 91, "Drain expiry erased skill damage");
        ESM::ENAMstruct entry{}; entry.mEffectID = ESM::MagicEffect::DrainAttribute;
        entry.mAttribute = ESM::Attribute::Intelligence;
        near(*MWMechanics::rateStatDamageEffect(entry, &victim, &victim), .5f, "Stock attribute priority changed");
        entry.mEffectID = ESM::MagicEffect::DrainSkill; entry.mAttribute = {}; entry.mSkill = ESM::Skill::ShortBlade;
        near(*MWMechanics::rateStatDamageEffect(entry, &victim, nullptr), 0, "Creature rated Drain Skill");
        // DamageAttribute Intelligence must use fPCbaseMagickaMult for players and fNPCbaseMagickaMult for NPCs.
        setting(store, "fPCbaseMagickaMult", 1.f);
        MWMechanics::NpcStats pcStats(store), npcStats(store);
        initialize(pcStats); initialize(npcStats);
        pcStats.setMagicka(MWMechanics::DynamicStat<float>(40.f));
        npcStats.setMagicka(MWMechanics::DynamicStat<float>(80.f));
        ESM::ENAMstruct intelDmg{}; intelDmg.mEffectID = ESM::MagicEffect::DamageAttribute;
        intelDmg.mAttribute = ESM::Attribute::Intelligence;
        applyPermanentStatEffect(pcStats, intelDmg, 10.f, store, false, true);
        applyPermanentStatEffect(npcStats, intelDmg, 10.f, store, false, false);
        near(pcStats.getMagicka().getBase(), 30.f, "Player Intelligence damage used NPC magicka multiplier");
        near(npcStats.getMagicka().getBase(), 60.f, "NPC Intelligence damage used wrong magicka multiplier");
    }

    void combatModifiers()
    {
        MWWorld::ESMStore store; content(store); setting(store, "fCombatInvisoMult", 1.f);
        MWMechanics::NpcStats caster(store), victim(store); initialize(caster); initialize(victim);
        const float ordinary = MWMechanics::getHitChance(store, caster, victim, 40, false, false);
        for (auto effect : {ESM::MagicEffect::Shield, ESM::MagicEffect::Sanctuary,
                ESM::MagicEffect::FortifyAttack, ESM::MagicEffect::Blind})
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mFlags = effect == ESM::MagicEffect::Blind ? ESM::MagicEffect::Harmful : 0;
            store.insertStatic(record);
            auto source = spell("modifier", effect, ESM::RT_Self, 17);
            require(bool(prepareInstantSpell(source, store, true)), "Timed combat modifier rejected");
            ESM::Enchantment constant; constant.blank(); constant.mId = effect;
            constant.mData.mType = ESM::Enchantment::ConstantEffect;
            constant.mEffects = source.mEffects; constant.mEffects.mList.front().mData.mDuration = 0;
            store.insertStatic(constant);
            require(bool(prepareConstantEffects(effect, store)),
                "Passive combat modifier rejected");
            source.mEffects.mList.front().mData.mDuration = -1;
            require(!prepareInstantSpell(source, store, true), "Negative-duration modifier accepted");
        }
        caster.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::FortifyAttack), MWMechanics::EffectParam(17));
        near(MWMechanics::getHitChance(store, caster, victim, 40, false, false), ordinary + 17, "Fortify Attack lost hit modifier");
        caster.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Blind), MWMechanics::EffectParam(5));
        victim.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Sanctuary), MWMechanics::EffectParam(7));
        near(MWMechanics::getHitChance(store, caster, victim, 40, false, false), ordinary + 5,
            "Blind and Sanctuary failed to compose with Fortify Attack");
    }
    void aiDispositionRules()
    {
        near(MWMechanics::fightDistanceBias(200.f, 50, .1f), 30.f,
            "Stock distance bias changed");
        near(MWMechanics::fightDispositionBias(70.f, 1.5f), -30.f,
            "Stock disposition bias changed");
        require(MWMechanics::aggressiveAtDistance(100, 20.f, -15.f)
            && !MWMechanics::aggressiveAtDistance(90, 20.f, -15.f),
            "Fight threshold changed");
        near(MWMechanics::fleeRating(40, .2f, 100.f, 1.f, 10.f), 130.f,
            "Low health flee rating changed");
        require(MWMechanics::fleeOverAttack(130.f, 50.f)
            && !MWMechanics::fleeOverAttack(130.f, 150.f)
            && !MWMechanics::fleeOverAttack(99.f, 0.f),
            "Flee attack competition changed");
        require(MWMechanics::dispositionWithCharm(74.9f, 25.f) == 99
            && MWMechanics::dispositionWithCharm(74.9f, 26.f) == 100,
            "Charm dialogue disposition changed");
        MWWorld::ESMStore store; content(store);
        const auto constant = [&](ESM::RefId effect) {
            ESM::Enchantment source; source.blank();
            source.mId = id("ai_constant_" + std::to_string(ESM::MagicEffect::refIdToIndex(effect)));
            source.mData.mType = ESM::Enchantment::ConstantEffect;
            source.mEffects.populate({{effect, {}, {}, ESM::RT_Self, 0, 0, 10, 10}});
            store.insertStatic(source);
            require(bool(prepareConstantEffects(source.mId, store)), "AI constant source rejected");
        };
        const std::array humanoid{ESM::MagicEffect::CalmHumanoid, ESM::MagicEffect::FrenzyHumanoid,
            ESM::MagicEffect::DemoralizeHumanoid, ESM::MagicEffect::RallyHumanoid};
        const std::array creature{ESM::MagicEffect::CalmCreature, ESM::MagicEffect::FrenzyCreature,
            ESM::MagicEffect::DemoralizeCreature, ESM::MagicEffect::RallyCreature};
        for (size_t slot = 0; slot < humanoid.size(); ++slot)
        {
            for (const auto effect : {humanoid[slot], creature[slot]})
            {
                ESM::MagicEffect record; record.blank(); record.mId = effect;
                record.mData.mSchool = ESM::Skill::Illusion; record.mData.mBaseCost = 1.f;
                store.insertStatic(record);
                constant(effect);
                auto source = spell("ai effect", effect, ESM::RT_Target);
                require(bool(prepareInstantSpell(source, store)), "AI family source rejected");
                const bool npc = effect == humanoid[slot];
                require(MWMechanics::validAiEffectTarget(effect, npc, false, false, true)
                    && !MWMechanics::validAiEffectTarget(effect, !npc, false, false, true)
                    && !MWMechanics::validAiEffectTarget(effect, true, true, false, true),
                    "AI Fight/Flee target type changed");
                const auto delta = MWMechanics::aiDispositionDelta(effect, 10.f);
                require(delta && delta->setting == (slot < 2 ? MWMechanics::AiSetting::Fight : MWMechanics::AiSetting::Flee)
                    && delta->modifier == (slot == 0 || slot == 3 ? -10.f : 10.f),
                    "AI Fight/Flee stock modifier changed");
            }
        }
        for (const auto effect : {ESM::MagicEffect::Charm, ESM::MagicEffect::CommandHumanoid,
                ESM::MagicEffect::CommandCreature, ESM::MagicEffect::TurnUndead})
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mSchool = ESM::Skill::Illusion; record.mData.mBaseCost = 1.f;
            store.insertStatic(record);
            constant(effect);
            require(bool(prepareInstantSpell(spell("ai special", effect, ESM::RT_Target), store)),
                "AI special source rejected");
        }
        require(MWMechanics::validAiEffectTarget(ESM::MagicEffect::Charm, true, false, false, true)
            && !MWMechanics::validAiEffectTarget(ESM::MagicEffect::Charm, false, false, false, true)
            && MWMechanics::validAiEffectTarget(ESM::MagicEffect::CommandHumanoid, true, false, false, true)
            && !MWMechanics::validAiEffectTarget(ESM::MagicEffect::CommandHumanoid, true, true, false, true)
            && !MWMechanics::validAiEffectTarget(ESM::MagicEffect::CommandHumanoid, true, false, false, false)
            && MWMechanics::validAiEffectTarget(ESM::MagicEffect::CommandCreature, false, false, false, true)
            && !MWMechanics::validAiEffectTarget(ESM::MagicEffect::CommandCreature, true, false, false, true)
            && MWMechanics::validAiEffectTarget(ESM::MagicEffect::TurnUndead, false, false, true, true)
            && !MWMechanics::validAiEffectTarget(ESM::MagicEffect::TurnUndead, false, false, false, true),
            "Charm, Command or TurnUndead target restriction changed");
    }

    void concealment()
    {
        MWWorld::ESMStore store; content(store); setting(store, "fCombatInvisoMult", 1.f);
        MWMechanics::NpcStats attacker(store), target(store); initialize(attacker); initialize(target);
        for (const auto effect : {ESM::MagicEffect::Invisibility, ESM::MagicEffect::Chameleon})
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mFlags = effect == ESM::MagicEffect::Invisibility ? ESM::MagicEffect::NoMagnitude : 0;
            store.insertStatic(record);
            auto source = spell("concealment", effect, ESM::RT_Self,
                effect == ESM::MagicEffect::Invisibility ? 0 : 75);
            require(prepareInstantSpell(source, store).has_value(), "Concealment admission changed");
            ESM::Enchantment constant; constant.blank(); constant.mId = effect;
            constant.mData.mType = ESM::Enchantment::ConstantEffect;
            constant.mEffects = source.mEffects;
            constant.mEffects.mList.front().mData.mDuration = 0;
            store.insertStatic(constant);
            require(prepareConstantEffects(effect, store, true).has_value(), "Concealment constant rejected");
        }
        const float ordinary = MWMechanics::getHitChance(store, attacker, target, 40, false, false);
        target.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Chameleon),
            MWMechanics::EffectParam(74.f));
        near(MWMechanics::magicConcealmentTarget(target), 74.f, "Chameleon awareness term changed");
        require(!MWMechanics::isTargetMagicallyHidden(target), "Subthreshold Chameleon hid the target");
        require(MWMechanics::getHitChance(store, attacker, target, 40, false, false) < ordinary,
            "Chameleon did not reach stock hit chance");
        target.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Chameleon),
            MWMechanics::EffectParam(1.f));
        require(MWMechanics::isTargetMagicallyHidden(target), "Stacked Chameleon missed the AI threshold");
        target.getMagicEffects() = {};
        target.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Invisibility),
            MWMechanics::EffectParam(1.f));
        near(MWMechanics::magicConcealmentTarget(target), 100.f, "Invisibility awareness term changed");
        require(MWMechanics::isTargetMagicallyHidden(target)
            && MWMechanics::getHitChance(store, attacker, target, 40, false, false) < ordinary,
            "Invisibility missed engine consumers");
    }

    void weapons()
    {
        MWWorld::ESMStore store; content(store);
        setting(store, "fDamageStrengthBase", .5f); setting(store, "fDamageStrengthMult", .01f);
        setting(store, "fAIMeleeWeaponMult", 1.f); setting(store, "fCombatInvisoMult", 1.f);
        MWMechanics::NpcStats caster(store), enemy(store); initialize(caster); initialize(enemy);
        ESM::Weapon weapon; weapon.blank(); weapon.mId = id("synthetic sword");
        weapon.mData.mType = ESM::Weapon::ShortBladeOneHand;
        weapon.mData.mHealth = 100; weapon.mData.mSpeed = 1.f;
        for (auto* range : {&weapon.mData.mChop, &weapon.mData.mSlash, &weapon.mData.mThrust})
            (*range)[0] = (*range)[1] = 10;
        near(MWMechanics::weaponRatingBaseDamage(weapon), 10.f, "Shared melee rating arithmetic changed");
        near(MWMechanics::weaponRatingScore(weapon, 10.f, 50.f, 2.f), 10.f, "Shared hit/speed scaling changed");
        AiMagicContext context{caster, &enemy};
        const auto healthy = rateAiWeapon(context, weapon, 100, -1.f, true, store);
        require(healthy && *healthy > 0.f, "Equipped weapon not rated");
        const auto worn = rateAiWeapon(context, weapon, 50, -1.f, true, store);
        require(worn && *worn < *healthy, "AI ignored weapon condition");
        near(*rateAiWeapon(context, weapon, 0, -1.f, true, store), 0.f, "Broken weapon competed");
        enemy.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::ResistNormalWeapons), MWMechanics::EffectParam(100.f));
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store), 0.f, "AI ignored normal resistance");
        enemy.getMagicEffects() = {};
        caster.getSkill(ESM::Skill::ShortBlade).setBase(0.f);
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store), 0.f, "Zero-skill weapon competed");
        caster.getSkill(ESM::Skill::ShortBlade).setBase(100.f);
        auto fire = spell("competing fire", ESM::MagicEffect::FireDamage, ESM::RT_Target);
        std::array<AiMagicSpell, 1> sources{{{&fire}}};
        const auto cast = prepareAiMagicCast(context, sources, {}, store);
        require(bool(cast), "Competition fixture has no cast");
        context.weaponRating = cast->rating;
        require(!prepareAiMagicCast(context, sources, {}, store), "Spell won a weapon tie");
        context.weaponRating -= .01f;
        require(bool(prepareAiMagicCast(context, sources, {}, store)), "Stronger spell lost to weapon");
        context.weaponRating = cast->rating + .01f;
        require(!prepareAiMagicCast(context, sources, {}, store), "Stronger weapon lost to spell");
        ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = id("competing item");
        enchantment.mData.mType = ESM::Enchantment::WhenUsed;
        enchantment.mData.mCost = 10; enchantment.mData.mCharge = 100; enchantment.mEffects = fire.mEffects;
        store.insertStatic(enchantment);
        std::array<AiMagicItem, 1> items{{{{41, -1}, enchantment.mId, -1.f, true}}};
        context.weaponRating = 0.f;
        const auto item = prepareAiMagicCast(context, sources, items, store);
        require(item && item->payment, "Item did not compete");
        context.weaponRating = item->rating;
        require(prepareAiMagicCast(context, sources, items, store)->payment.has_value(), "Weapon won an item tie");
        context.weaponRating += .01f;
        require(!prepareAiMagicCast(context, sources, items, store), "Weaker item beat weapon");
        enchantment.mData.mType = ESM::Enchantment::WhenStrikes; store.overrideRecord(enchantment);
        weapon.mEnchant = enchantment.mId;
        const auto charged = rateAiWeapon(context, weapon, 100, -1.f, true, store);
        const auto depleted = rateAiWeapon(context, weapon, 100, 0.f, true, store);
        require(charged && depleted && *charged > *depleted, "AI ignored usable strike charge");
        enchantment.mEffects.mList.back().mData.mEffectID = ESM::MagicEffect::Levitate;
        store.overrideRecord(enchantment);
        require(!rateAiWeapon(context, weapon, 100, -1.f, true, store), "Unsupported strike rated partially");
        weapon.mEnchant = {};
        weapon.mData.mType = ESM::Weapon::MarksmanBow;
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store), 0.f, "Bow without ammo competed");
        const auto bow = rateAiWeapon(context, weapon, 100, -1.f, true, store, 10.f);
        require(bow && *bow > *healthy, "Bow did not include arrow rating");
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store, 0.f, 10.f), 0.f,
            "Bow accepted bolts");
        weapon.mData.mType = ESM::Weapon::MarksmanCrossbow;
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store, 10.f), 0.f, "Crossbow accepted arrows");
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store, 0.f, 10.f), *bow, "Crossbow omitted bolts");
        weapon.mData.mType = ESM::Weapon::MarksmanThrown;
        near(*rateAiWeapon(context, weapon, 0, -1.f, true, store), *healthy * 2.f, "Thrown damage/condition changed");
        context.enemyUnderwater = true;
        near(*rateAiWeapon(context, weapon, 0, -1.f, true, store), 0.f, "Ranged targeted underwater enemy");
        context.enemyUnderwater = false;
        context.outsideEnemyReach = true;
        setting(store, "fAIRangeMeleeWeaponMult", 3.f);
        near(*rateAiWeapon(context, weapon, 0, -1.f, true, store), *healthy * 6.f, "Ranged distance multiplier omitted");
        context.outsideEnemyReach = false;
        weapon.mData.mType = ESM::Weapon::Arrow;
        weapon.mData.mSpeed = 10.f;
        near(*rateAiWeapon(context, weapon, 0, -1.f, true, store), *healthy, "Ammo speed/condition changed rating");
        weapon.mData.mSpeed = 1.f;
        weapon.mData.mType = ESM::Weapon::ShortBladeOneHand;
        for (auto* range : {&weapon.mData.mChop, &weapon.mData.mSlash, &weapon.mData.mThrust}) (*range)[0] = (*range)[1] = 0;
        near(MWMechanics::weaponRatingBaseDamage(weapon), 0.f, "Zero-damage weapon rating is not finite");
        setting(store, "fAIMeleeWeaponMult", 2.f);
        for (auto* range : {&weapon.mData.mChop, &weapon.mData.mSlash, &weapon.mData.mThrust}) (*range)[0] = (*range)[1] = 10;
        near(*rateAiWeapon(context, weapon, 100, -1.f, true, store), *healthy * 2.f, "AI cached another content rating");
        for (float invalid : {-1.f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()})
        {
            context.weaponRating = invalid;
            bool rejected = false;
            try { prepareAiMagicCast(context, sources, items, store); }
            catch (const std::invalid_argument&) { rejected = true; }
            require(rejected, "Malformed competition rating accepted");
        }
        near(caster.getMagicka().getCurrent(), 100.f, "Competition spent magicka");
        near(items[0].charge, -1.f, "Competition spent charge");
    }

    void selection()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), enemy(store); initialize(caster); initialize(enemy);
        auto fire = spell("synthetic fire", ESM::MagicEffect::FireDamage, ESM::RT_Target);
        auto frost = spell("synthetic frost", ESM::MagicEffect::FrostDamage, ESM::RT_Target);
        auto heal = spell("synthetic heal", ESM::MagicEffect::RestoreHealth, ESM::RT_Self);
        auto ward = spell("synthetic ward", ESM::MagicEffect::ResistMagicka, ESM::RT_Self);
        std::array<AiMagicSpell, 4> spells{{{&fire}, {&frost}, {&heal}, {&ward}}};
        AiMagicContext context{caster, &enemy};
        auto selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == fire.mId, "Stable spell ordering changed");
        near(selected->rating, 30.f, "Target effect cost or AI GMST multiplier changed");
        MWMechanics::MagicEffects resistance;
        resistance.add(MWMechanics::EffectKey(ESM::MagicEffect::ResistFire), MWMechanics::EffectParam(100.f));
        enemy.getMagicEffects() = resistance;
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == frost.mId, "AI ignored target elemental resistance");
        spells[1].racialPower = true;
        require(!prepareAiMagicCast(context, spells, {}, store), "AI selected a racial spell or useless ward/heal");
        spells[1].racialPower = false; spells[1].activeOnEnemy = true;
        require(!prepareAiMagicCast(context, spells, {}, store), "AI refreshed an active target spell");
        spells[1].activeOnEnemy = false;
        context.casterUnderwater = true;
        require(!prepareAiMagicCast(context, spells, {}, store), "AI launched Target magic underwater");
        context.casterUnderwater = false; context.enemyUnderwater = true;
        require(!prepareAiMagicCast(context, spells, {}, store), "AI targeted an underwater enemy");
        context.enemyUnderwater = false;
        auto health = caster.getHealth(); health.setCurrent(10.f); caster.setHealth(health);
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == heal.mId, "Injured AI did not prefer restoration");
        spells[2].activeOnSelf = true;
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == frost.mId, "Active self restoration did not suppress recast");
        spells[2].activeOnSelf = false;
        context.enemy = nullptr;
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == heal.mId, "Self restoration required an enemy");
        caster.setKnockedDown(true);
        require(!prepareAiMagicCast(context, spells, {}, store), "Knocked AI selected a cast");
        caster.setKnockedDown(false);

        ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = id("synthetic used");
        enchantment.mData.mType = ESM::Enchantment::WhenUsed;
        enchantment.mData.mCost = 10; enchantment.mData.mCharge = 100;
        enchantment.mEffects = heal.mEffects; store.insertStatic(enchantment);
        std::array<AiMagicItem, 2> items{{{{41, -1}, enchantment.mId, -1.f, true},
            {{42, -1}, enchantment.mId, -1.f, true}}};
        selected = prepareAiMagicCast(context, spells, items, store);
        require(selected && selected->payment && selected->payment->instance == items[0].instance,
            "AI lost item preference, stable ordering or source instance");
        const auto payment = prepareEnchantmentCast(enchantment, caster, -1.f, store, true);
        near(selected->payment->after, payment->chargeAfter, "AI charge diverged from player preparation");
        near(items[0].charge, -1.f, "Selection mutated item charge");
        near(caster.getHealth().getCurrent(), 10.f, "Selection applied effects");
        near(caster.getMagicka().getCurrent(), 100.f, "Selection spent magicka");
        items[0].equipped = false; items[1].charge = 0.f;
        selected = prepareAiMagicCast(context, spells, items, store);
        require(selected && !selected->payment, "Unequipped or depleted WhenUsed item selected");
        items[0].equipped = true; items[0].activeOnSelf = true;
        selected = prepareAiMagicCast(context, spells, items, store);
        require(selected && !selected->payment, "AI refreshed active item self effects");
        items[0].activeOnSelf = false;
        MWMechanics::MagicEffects silence;
        silence.add(MWMechanics::EffectKey(ESM::MagicEffect::Silence), MWMechanics::EffectParam(1.f)); caster.getMagicEffects() = silence;
        selected = prepareAiMagicCast(context, spells, items, store);
        require(selected && selected->payment, "Silence incorrectly blocked enchanted item use");
        require(!prepareAiMagicCast(context, spells, {}, store), "Silenced AI selected a spell");
        caster.getMagicEffects() = {};

        // Changing content must change ratings; no function-static GMST cache.
        context.enemy = &enemy;
        spells[2].activeOnSelf = true;
        setting(store, "fAIRangeMagicSpellMult", 7.f);
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == frost.mId, "Changed content lost viable source");
        near(selected->rating, 70.f, "AI retained another content context's GMST");
    }
    void rejection()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), enemy(store); initialize(caster); initialize(enemy);
        auto valid = spell("valid", ESM::MagicEffect::DamageHealth, ESM::RT_Target);
        auto malformed = valid; malformed.mId = id("mixed unsupported");
        auto unsupported = valid.mEffects.mList.front(); unsupported.mData.mEffectID = ESM::MagicEffect::Mark;
        malformed.mEffects.mList.push_back(unsupported);
        std::array<AiMagicSpell, 2> spells{{{&malformed}, {&valid}}};
        const AiMagicContext context{caster, &enemy};
        auto selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == valid.mId && selected->spell.effects.effects.size() == 1,
            "Unsupported mixed record was partially selected");
        malformed.mEffects = valid.mEffects;
        malformed.mData.mFlags = ESM::Spell::F_Autocalc;
        malformed.mEffects.mList.front().mData.mMagnMin = std::numeric_limits<int>::max();
        malformed.mEffects.mList.front().mData.mMagnMax = std::numeric_limits<int>::max();
        selected = prepareAiMagicCast(context, spells, {}, store);
        require(selected && selected->effectSource == valid.mId,
            "Malformed autocalc source bypassed effect bounds during restoration rating");
        auto magicka = caster.getMagicka(); magicka.setCurrent(4.f); caster.setMagicka(magicka);
        require(!prepareAiMagicCast(context, spells, {}, store), "Unaffordable spell selected");
        magicka.setCurrent(100.f); caster.setMagicka(magicka);
        const auto rejects = [&](auto candidates, auto items) {
            bool rejected = false;
            try { (void)prepareAiMagicCast(context, candidates, items, store); }
            catch (const std::invalid_argument&) { rejected = true; }
            require(rejected, "Malformed AI source domain accepted");
        };
        std::array<AiMagicItem, 2> duplicate{{{{1, -1}, id("unused")}, {{1, -1}, id("unused")}}};
        rejects(std::span(spells), std::span(duplicate));
        duplicate[1].instance = {2, -1}; duplicate[1].charge = std::numeric_limits<float>::quiet_NaN();
        rejects(std::span(spells), std::span(duplicate));
        spells[1].record = nullptr;
        rejects(std::span(spells), std::span<const AiMagicItem>{});
        std::vector<AiMagicSpell> oversized(MaximumAiMagicSources + 1, AiMagicSpell{&valid});
        rejects(std::span(oversized), std::span<const AiMagicItem>{});
        near(caster.getMagicka().getCurrent(), 100.f, "Rejected selection mutated caster");
    }
    void effectFamilyRules()
    {
        MWWorld::ESMStore store; content(store);
        setting(store, "fElementalShieldMult", .1f); setting(store, "fNPCbaseMagickaMult", 1.f);
        MWMechanics::NpcStats attacker(store), victim(store); initialize(attacker); initialize(victim);
        const std::array shields{ESM::MagicEffect::FireShield, ESM::MagicEffect::LightningShield, ESM::MagicEffect::FrostShield};
        const std::array elements{ESM::MagicEffect::FireDamage, ESM::MagicEffect::ShockDamage, ESM::MagicEffect::FrostDamage};
        const std::array resist{ESM::MagicEffect::ResistFire, ESM::MagicEffect::ResistShock, ESM::MagicEffect::ResistFrost};
        const std::array weak{ESM::MagicEffect::WeaknessToFire, ESM::MagicEffect::WeaknessToShock, ESM::MagicEffect::WeaknessToFrost};
        for (size_t i = 0; i < shields.size(); ++i)
        {
            ESM::MagicEffect record; record.blank(); record.mId = shields[i]; store.insertStatic(record);
            auto cast = spell("shield", shields[i], ESM::RT_Self, 20);
            require(prepareInstantSpell(cast, store).has_value(), "Shield admission rejected");
            ESM::Enchantment constant; constant.blank(); constant.mId = id("shield_constant");
            constant.mData.mType = ESM::Enchantment::ConstantEffect; constant.mEffects = cast.mEffects;
            constant.mEffects.mList.front().mData.mDuration = 0;
            if (i) store.overrideRecord(constant); else store.insertStatic(constant);
            require(prepareConstantEffects(constant.mId, store, true).has_value(), "Shield constant rejected");
            victim.getMagicEffects() = {}; attacker.getMagicEffects() = {};
            victim.getMagicEffects().add(MWMechanics::EffectKey(shields[i]), MWMechanics::EffectParam(20.f));
            victim.getMagicEffects().add(MWMechanics::EffectKey(shields[i]), MWMechanics::EffectParam(30.f));
            near(MWMechanics::getEffectResistanceAttribute(elements[i], &victim.getMagicEffects()), 50.f, "Shield resistance failed to stack");
            for (float resistance : {-50.f, 0.f, 50.f, 150.f})
            {
                attacker.getMagicEffects() = {};
                attacker.getMagicEffects().add(MWMechanics::EffectKey(resistance < 0 ? weak[i] : resist[i]),
                    MWMechanics::EffectParam(std::abs(resistance)));
                Misc::Rng::Generator rng{123}, expectedRng{123};
                const float save = 100.f + .2f * 40.f + .1f * 40.f;
                const float protection = std::min(100.f, std::max(0.f, save * 1.25f - Misc::Rng::roll0to99(expectedRng)) + resistance);
                const auto damage = MWMechanics::elementalShieldDamage(store, attacker, 100.f, victim, rng);
                near(damage[i].value(), 5.f * (1.f - .01f * protection), "Shield save/resistance formula changed");
                require(Misc::Rng::serialize(rng) == Misc::Rng::serialize(expectedRng), "Shield consumed wrong RNG count");
                for (size_t j = 0; j < shields.size(); ++j) if (j != i) require(!damage[j], "Shield damaged unrelated element");
            }
        }
        victim.getMagicEffects() = {};
        Misc::Rng::Generator rng{123}; const auto before = Misc::Rng::serialize(rng);
        MWMechanics::elementalShieldDamage(store, attacker, 0.f, victim, rng);
        require(Misc::Rng::serialize(rng) == before, "Absent shields rolled RNG");
        MWMechanics::applyAttributeDamage(victim, ESM::Attribute::Intelligence, 100.f, 1.f);
        near(victim.getAttribute(ESM::Attribute::Intelligence).getDamage(), 40.f, "Attribute damage exceeded modified value");
        MWMechanics::applyAttributeDamage(victim, ESM::Attribute::Intelligence, -100.f, 1.f);
        near(victim.getAttribute(ESM::Attribute::Intelligence).getDamage(), 0.f, "Attribute restore exceeded damage");
        MWMechanics::applySkillDamage(victim, ESM::Skill::ShortBlade, 200.f);
        near(victim.getSkill(ESM::Skill::ShortBlade).getDamage(), 100.f, "Skill damage exceeded modified value");
        MWMechanics::applySkillDamage(victim, ESM::Skill::ShortBlade, -200.f);
        near(victim.getSkill(ESM::Skill::ShortBlade).getDamage(), 0.f, "Skill restore exceeded damage");
    }
    void interference()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store); initialize(caster);
        auto ordinary = spell("ordinary", ESM::MagicEffect::RestoreHealth, ESM::RT_Self);
        ordinary.mData.mFlags = 0;
        auto always = ordinary; always.mData.mFlags = ESM::Spell::F_Always;
        for (auto effect : {ESM::MagicEffect::Silence, ESM::MagicEffect::Sound})
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mSchool = ESM::Skill::Illusion; record.mData.mBaseCost = 10.f;
            record.mData.mFlags = ESM::MagicEffect::Harmful;
            if (effect == ESM::MagicEffect::Silence) record.mData.mFlags |= ESM::MagicEffect::NoMagnitude;
            store.insertStatic(record);
            auto interference = spell("interference", effect, ESM::RT_Touch,
                effect == ESM::MagicEffect::Silence ? 0 : 1000);
            require(prepareInstantSpell(interference, store).has_value(), "Interference admission lost NoMagnitude rules");
            caster.getMagicEffects() = {};
            near(MWMechanics::getSpellSuccessChance(ordinary, caster, store), 100.f, "Control spell is not certain");
            caster.getMagicEffects().add(MWMechanics::EffectKey(effect),
                MWMechanics::EffectParam(effect == ESM::MagicEffect::Silence ? 1.f : 1000.f));
            near(MWMechanics::getSpellSuccessChance(ordinary, caster, store), 0.f, "Interference did not prevent ordinary success");
            near(MWMechanics::getSpellSuccessChance(always, caster, store),
                effect == ESM::MagicEffect::Silence ? 0.f : 100.f, "Always flag ignored stock interference precedence");
            auto prepared = prepareInstantSpell(ordinary, store);
            Misc::Rng::Generator rng{17}, expected{17};
            Misc::Rng::roll0to99(expected);
            const auto before = caster.getMagicka().getCurrent();
            const auto result = launchInstantSpell(*prepared, caster, store, rng, false, false);
            require(!result.succeeded && Misc::Rng::serialize(rng) == Misc::Rng::serialize(expected),
                "Failed spell changed stock success-roll consumption");
            near(caster.getMagicka().getCurrent(), before - prepared->cost, "Failed spell was not charged once");
            ESM::Enchantment item; item.blank(); item.mEffects = ordinary.mEffects;
            item.mData.mType = ESM::Enchantment::WhenUsed; item.mData.mCost = 5; item.mData.mCharge = 50;
            require(prepareEnchantmentCast(item, caster, -1.f, store, true)->affordable,
                "Interference blocked enchanted item");
            caster.getMagicEffects() = {};
            MWMechanics::NpcStats enemy(store); initialize(enemy);
            const std::array spells{AiMagicSpell{&interference}};
            AiMagicContext context{caster, &enemy};
            require(!prepareAiMagicCast(context, spells, {}, store), "AI targeted a non-caster with interference");
            enemy.setDrawState(MWMechanics::DrawState::Spell);
            require(bool(prepareAiMagicCast(context, spells, {}, store)), "AI skipped interference against a caster");
            enemy.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Silence), MWMechanics::EffectParam(1.f));
            near(*MWMechanics::rateCastingInterferenceEffect(interference.mEffects.mList[0].mData, &enemy, false),
                effect == ESM::MagicEffect::Silence ? 1.f : 0.f, "AI ignored stock Sound redundancy rule");
            require(!prepareAiMagicCast(context, spells, {}, store), "AI ignored redundant Sound or active NoMagnitude effect");
            enemy.getMagicEffects() = {};
            enemy.setKnockedDown(true);
            require(!prepareAiMagicCast(context, spells, {}, store), "AI targeted knocked-down caster with interference");
            enemy.setKnockedDown(false);
            enemy.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Paralyze), MWMechanics::EffectParam(1.f));
            require(!prepareAiMagicCast(context, spells, {}, store), "AI targeted paralyzed caster with interference");
            context.enemy = nullptr;
            require(!prepareAiMagicCast(context, spells, {}, store), "AI interference invented an enemy");
        }
        // Sound is subtracted before the fatigue multiplier and final cap.
        caster.getMagicEffects() = {};
        caster.getSkill(ESM::Skill::Destruction).setBase(25.f);
        auto fatigue = caster.getFatigue(); fatigue.setCurrent(50.f); caster.setFatigue(fatigue);
        const float before = MWMechanics::getSpellSuccessChance(ordinary, caster, store, false, false);
        caster.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Sound), MWMechanics::EffectParam(10.f));
        caster.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Sound), MWMechanics::EffectParam(5.f));
        near(MWMechanics::getSpellSuccessChance(ordinary, caster, store, false, false),
            before - 15.f * caster.getFatigueTerm(store), "Stacked Sound lost stock fatigue scaling");
    }

    void launch()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), enemy(store); initialize(caster); initialize(enemy);
        auto source = spell("launch source", ESM::MagicEffect::DamageHealth, ESM::RT_Target);
        const std::array spells{AiMagicSpell{&source}};
        const auto selected = prepareAiMagicCast({caster, &enemy}, spells, {}, store);
        require(bool(selected), "AI launch plan absent");
        Misc::Rng::Generator rng{17};
        const auto before = Misc::Rng::serialize(rng);
        const auto first = launchInstantSpell(selected->spell, caster, store, rng, false, false);
        require(first.succeeded, "Always-success AI source failed shared launch");
        near(caster.getMagicka().getCurrent(), 95.f, "AI launch did not spend player spell cost");
        near(enemy.getHealth().getCurrent(), 100.f, "AI launch applied Target effects before contact");
        require(Misc::Rng::serialize(rng) != before, "AI launch did not use explicit RNG");
        source.mData.mFlags = 0;
        caster.getSkill(ESM::Skill::Destruction).setBase(0.f);
        source.mData.mCost = 100;
        auto magicka = caster.getMagicka(); magicka.setCurrent(100.f); caster.setMagicka(magicka);
        const auto prepared = prepareInstantSpell(source, store, true);
        const auto failed = launchInstantSpell(*prepared, caster, store, rng, false, false);
        require(!failed.succeeded, "Impossible spell chance unexpectedly succeeded");
        near(caster.getMagicka().getCurrent(), 0.f, "Failed cast did not retain shared prescribed cost");
        source.mData.mType = ESM::Spell::ST_Power; source.mData.mCost = 5;
        magicka.setCurrent(100.f); caster.setMagicka(magicka);
        const auto power = prepareInstantSpell(source, store, true, true);
        require(power && !prepareInstantSpell(source, store, true, false), "Power bypassed allowPowers gate");
        require(launchInstantSpell(*power, caster, store, rng, false, false).succeeded,
            "Power used ordinary skill failure instead of stock success");
        near(caster.getMagicka().getCurrent(), 95.f, "Power ignored its authored stock cost");
        caster.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Silence), MWMechanics::EffectParam(1.f));
        require(!launchInstantSpell(*power, caster, store, rng, false, false).succeeded,
            "Power bypassed stock Silence");
        require(!prepareAiMagicCast({caster, &enemy}, spells, {}, store), "Stock AI selected a power");
    }

    void items()
    {
        MWWorld::ESMStore store; content(store);
        MWMechanics::NpcStats caster(store), enemy(store); initialize(caster); initialize(enemy);
        auto attack = spell("mixed source", ESM::MagicEffect::FireDamage, ESM::RT_Target);
        auto weakness = spell("weakness", ESM::MagicEffect::WeaknessToFire, ESM::RT_Target);
        attack.mEffects.mList.insert(attack.mEffects.mList.begin(), weakness.mEffects.mList.front());
        ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = id("ordered enchanted source");
        enchantment.mData.mType = ESM::Enchantment::WhenUsed;
        enchantment.mData.mCost = 10; enchantment.mData.mCharge = 100; enchantment.mEffects = attack.mEffects;
        store.insertStatic(enchantment);
        std::array sources{AiMagicSpell{&attack}};
        std::array items{AiMagicItem{{7, -1}, enchantment.mId, -1.f, true}};
        const AiMagicContext context{caster, &enemy};
        auto selected = prepareAiMagicCast(context, sources, items, store);
        require(selected && selected->payment, "Target WhenUsed did not beat the equivalent spell");
        require(selected->spell.effects.effects.size() == 2
                && selected->spell.effects.effects[0].mEffectID == ESM::MagicEffect::WeaknessToFire
                && selected->spell.effects.effects[1].mEffectID == ESM::MagicEffect::FireDamage,
            "AI preparation reordered or merged weakness and damage");
        items[0].enemyDuration = 3.01f;
        selected = prepareAiMagicCast(context, sources, items, store);
        require(selected && !selected->payment, "AI refreshed a long-running item target effect");
        items[0].enemyDuration = 3.f;
        selected = prepareAiMagicCast(context, sources, items, store);
        require(selected && selected->payment, "AI lost stock three-second item refresh boundary");
        sources[0].activeOnEnemy = true;
        items[0].enemyDuration = 4.f;
        require(!prepareAiMagicCast(context, sources, items, store), "Both active sources remained selectable");
        sources[0].activeOnEnemy = false; items[0].enemyDuration = 0.f;
        caster.getSkill(ESM::Skill::Enchant).setBase(0.f);
        const auto unskilled = prepareAiMagicCast(context, {}, items, store);
        caster.getSkill(ESM::Skill::Enchant).setBase(100.f);
        const auto skilled = prepareAiMagicCast(context, {}, items, store);
        require(unskilled && skilled && unskilled->payment->after < skilled->payment->after,
            "Item preparation ignored the selected NPC's Enchant skill");
        // Charge is a proposed payment. Re-preparation cannot spend it, including
        // when a caller discards a candidate after a failed persistence attempt.
        const auto retry = prepareAiMagicCast(context, {}, items, store);
        require(retry && retry->payment->before == skilled->payment->before
                && retry->payment->after == skilled->payment->after,
            "Discard/retry changed the selected item's proposed payment");
        auto strike = enchantment; strike.mData.mType = ESM::Enchantment::WhenStrikes;
        store.overrideRecord(strike);
        require(!prepareAiMagicCast(context, {}, items, store), "WhenStrikes item entered AI use selection");
        auto once = enchantment; once.mData.mType = ESM::Enchantment::CastOnce;
        store.overrideRecord(once);
        require(!prepareAiMagicCast(context, {}, items, store), "Unimplemented AI CastOnce selection was enabled");
    }

    void awarenessRules()
    {
        MWWorld::ESMStore store; content(store);
        for (const auto [name, value] : {std::pair{"fSneakSkillMult", .5f}, {"fSneakBootMult", -1.f},
                {"fSneakDistanceBase", 1.f}, {"fSneakDistanceMultiplier", .001f},
                {"fSneakNoViewMult", .5f}, {"fSneakViewMult", 1.5f}}) setting(store, name, value);
        MWMechanics::NpcStats target(store), observer(store); initialize(target); initialize(observer);
        MWMechanics::AwarenessContext context;
        context.targetSneak = 80.f; context.observerSneak = 20.f;
        context.targetPosition = {0, 100, 0}; context.observerPosition = {0, 0, 0};
        context.observerDirection = osg::Vec3f(0, 1, 0);
        const float targetFatigue = target.getFatigueTerm(store), observerFatigue = observer.getFatigueTerm(store);
        near(MWMechanics::awarenessTarget(store, target, observer, context), -32.f * observerFatigue * 1.5f,
            "Visible standing target omitted observer stats or facing");
        context.sneaking = true; context.bootWeight = 10.f;
        near(MWMechanics::awarenessTarget(store, target, observer, context),
            42.f * 1.1f * targetFatigue - 32.f * observerFatigue * 1.5f, "Sneak skill/boots/distance terms changed");
        context.observerDirection = osg::Vec3f(0, -1, 0);
        near(MWMechanics::awarenessTarget(store, target, observer, context),
            42.f * 1.1f * targetFatigue - 32.f * observerFatigue * .5f, "Behind-observer term changed");
        observer.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Blind), MWMechanics::EffectParam(30.f));
        target.getMagicEffects().add(MWMechanics::EffectKey(ESM::MagicEffect::Chameleon), MWMechanics::EffectParam(75.f));
        near(MWMechanics::awarenessTarget(store, target, observer, context),
            42.f * 1.1f * targetFatigue + 75.f - 2.f * observerFatigue * .5f, "Blind/concealment terms changed");
        context.observerDirection.reset(); context.sneaking = false;
        near(MWMechanics::awarenessTarget(store, target, observer, context), 75.f, "Absent-node stock context changed");
        context.observerDirection = osg::Vec3f(0, 1, 0); context.targetPosition = {};
        require(std::isfinite(MWMechanics::awarenessTarget(store, target, observer, context)), "Coincident awareness is nonfinite");
        context.sneaking = true; context.targetPosition = {0, 100, 0};
        const float rested = MWMechanics::awarenessTarget(store, target, observer, context);
        auto fatigue = target.getFatigue(); fatigue.setCurrent(0.f); target.setFatigue(fatigue);
        require(MWMechanics::awarenessTarget(store, target, observer, context) < rested, "Exhausted sneak kept rested concealment");
    }

    void mixedPassiveRules()
    {
        MWWorld::ESMStore store; content(store);
        const std::array effects{ESM::MagicEffect::FortifyAttribute, ESM::MagicEffect::FortifySkill,
            ESM::MagicEffect::Jump, ESM::MagicEffect::SlowFall, ESM::MagicEffect::RallyHumanoid,
            ESM::MagicEffect::BoundDagger, ESM::MagicEffect::SummonScamp, ESM::MagicEffect::Invisibility};
        ESM::Spell ability; ability.blank(); ability.mId = id("mixed_ability"); ability.mData.mType = ESM::Spell::ST_Ability;
        for (const auto effect : effects)
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            if (effect == ESM::MagicEffect::BoundDagger || effect == ESM::MagicEffect::SummonScamp
                || effect == ESM::MagicEffect::Invisibility) record.mData.mFlags = ESM::MagicEffect::NoMagnitude;
            store.insertStatic(record);
            ESM::ENAMstruct entry{effect, {}, {}, ESM::RT_Self, 7, 9, 10, 20};
            if (effect == ESM::MagicEffect::FortifyAttribute) entry.mAttribute = ESM::Attribute::Strength;
            if (effect == ESM::MagicEffect::FortifySkill) entry.mSkill = ESM::Skill::Acrobatics;
            ability.mEffects.mList.push_back({entry, uint32_t(ability.mEffects.mList.size())});
        }
        ESM::Enchantment constant; constant.blank(); constant.mId = id("mixed_constant");
        constant.mData.mType = ESM::Enchantment::ConstantEffect; constant.mEffects = ability.mEffects; store.insertStatic(constant);
        const auto passive = preparePassiveActorEffects(ability, store);
        const auto equipped = prepareConstantEffects(constant.mId, store);
        require(passive && equipped && passive->effects.size() == 8 && equipped->effects.size() == 8,
            "Mixed ability and constant plans differ or reject shared families");
        for (const auto& effect : passive->effects)
            require(effect.mDuration == 0 && effect.mArea == 0 && effect.mRange == ESM::RT_Self, "Passive normalization changed");
        auto mixedRanges = ability;
        mixedRanges.mEffects.mList[0].mData.mRange = ESM::RT_Touch;
        auto rangedConstant = constant; rangedConstant.mId = id("mixed_range_constant");
        rangedConstant.mEffects = mixedRanges.mEffects; store.insertStatic(rangedConstant);
        const auto ranges = preparePassiveActorEffects(mixedRanges, store);
        const auto constantRanges = prepareConstantEffects(rangedConstant.mId, store);
        require(ranges && constantRanges && ranges->effects.size() == 8 && constantRanges->effects.size() == 8
            && ranges->effects[0].mRange == ESM::RT_Touch && ranges->effects[1].mSkill == ESM::Skill::Acrobatics,
            "Passive range no-op rejected the source or changed later ordinals");
        require(!preparePassiveActorEffects(ability, store, false, true), "Mixed summon source crossed disabled summon gate");
        ESM::MagicEffect weakness; weakness.blank(); weakness.mId = ESM::MagicEffect::WeaknessToFrost;
        weakness.mData.mFlags = ESM::MagicEffect::Harmful; store.insertStatic(weakness);
        ability.mEffects.populate({{weakness.mId, {}, {}, ESM::RT_Self, 0, 0, 60, 60}});
        constant.mId = id("stock_weakness_constant"); constant.mEffects = ability.mEffects; store.insertStatic(constant);
        require(preparePassiveActorEffects(ability, store) && prepareConstantEffects(constant.mId, store),
            "Stock Atronach weakness rejected");
        ability.mEffects.populate({{ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 0, 6, 6}});
        require(preparePassiveActorEffects(ability, store).has_value(),
            "Stock Bear regeneration ability rejected");
        ability.mEffects.mList.back().mData.mRange = ESM::RT_Target;
        const auto ignored = preparePassiveActorEffects(ability, store);
        require(ignored && ignored->effects.front().mRange == ESM::RT_Target,
            "Stock ignored Target ability rejected");
        for (const auto effect : {ESM::MagicEffect::DrainAttribute, ESM::MagicEffect::DrainSkill,
                ESM::MagicEffect::Blind, ESM::MagicEffect::Paralyze, ESM::MagicEffect::Silence,
                ESM::MagicEffect::Sound, ESM::MagicEffect::DamageHealth, ESM::MagicEffect::FireDamage})
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mFlags = ESM::MagicEffect::Harmful;
            if (effect == ESM::MagicEffect::Paralyze || effect == ESM::MagicEffect::Silence)
                record.mData.mFlags |= ESM::MagicEffect::NoMagnitude;
            store.overrideRecord(record);
            ESM::ENAMstruct entry{effect, {}, {}, ESM::RT_Self, 0, 0, 0, 10};
            if (effect == ESM::MagicEffect::DrainAttribute) entry.mAttribute = ESM::Attribute::Willpower;
            if (effect == ESM::MagicEffect::DrainSkill) entry.mSkill = ESM::Skill::Alteration;
            ability.mEffects.populate({entry});
            constant.mId = id("harmful_constant_" + effect.toDebugString()); constant.mEffects = ability.mEffects;
            store.insertStatic(constant);
            require(preparePassiveActorEffects(ability, store) && prepareConstantEffects(constant.mId, store),
                "Supported passive consumer rejected harmful or zero-magnitude source");
        }
    }

    void passiveStatRules()
    {
        MWWorld::ESMStore store; content(store);
        setting(store, "fNPCbaseMagickaMult", 1.f);
        const std::array family{ESM::MagicEffect::DamageAttribute, ESM::MagicEffect::RestoreAttribute,
            ESM::MagicEffect::DamageSkill, ESM::MagicEffect::RestoreSkill, ESM::MagicEffect::DrainHealth,
            ESM::MagicEffect::DrainMagicka, ESM::MagicEffect::DrainFatigue, ESM::MagicEffect::StuntedMagicka,
            ESM::MagicEffect::DisintegrateWeapon, ESM::MagicEffect::DisintegrateArmor};
        for (const auto effect : family)
        {
            ESM::MagicEffect record; record.blank(); record.mId = effect;
            record.mData.mFlags = ESM::MagicEffect::Harmful;
            if (effect == ESM::MagicEffect::StuntedMagicka)
                record.mData.mFlags |= ESM::MagicEffect::NoMagnitude;
            store.overrideRecord(record);
            ESM::ENAMstruct entry{effect, {}, {}, ESM::RT_Self, 7, 9, 2, 2};
            if (effect == ESM::MagicEffect::DamageAttribute || effect == ESM::MagicEffect::RestoreAttribute)
                entry.mAttribute = ESM::Attribute::Willpower;
            if (effect == ESM::MagicEffect::DamageSkill || effect == ESM::MagicEffect::RestoreSkill)
                entry.mSkill = ESM::Skill::Alteration;
            ESM::Spell ability; ability.blank(); ability.mData.mType = ESM::Spell::ST_Ability;
            ability.mEffects.populate({entry});
            ESM::Enchantment constant; constant.blank(); constant.mId = id("passive_stat_" + effect.toDebugString());
            constant.mData.mType = ESM::Enchantment::ConstantEffect; constant.mEffects = ability.mEffects;
            store.insertStatic(constant);
            const auto plan = preparePassiveActorEffects(ability, store);
            require(plan && plan->effects.front().mArea == 0 && plan->effects.front().mDuration == 0
                && prepareConstantEffects(constant.mId, store),
                "Passive stat/wear family admission or normalization changed");
            ability.mEffects.mList.front().mData.mMagnMax = MaximumMagicMagnitude + 1;
            require(!preparePassiveActorEffects(ability, store),
                "Passive stat family bypassed magnitude bounds");
            ability.mEffects.mList.front().mData = entry;
            if (!entry.mAttribute.empty()) ability.mEffects.mList.front().mData.mAttribute = {};
            else if (!entry.mSkill.empty()) ability.mEffects.mList.front().mData.mSkill = {};
            else ability.mEffects.mList.front().mData.mAttribute = ESM::Attribute::Luck;
            require(!preparePassiveActorEffects(ability, store),
                "Passive stat family bypassed argument validation");
        }
        MWMechanics::NpcStats ability(store), constant(store); initialize(ability); initialize(constant);
        ESM::ENAMstruct entry{ESM::MagicEffect::DamageSkill, ESM::Skill::Alteration, {}, ESM::RT_Self, 0, 0, 2, 2};
        applyPermanentStatEffect(ability, entry, 2, store, true);
        applyPermanentStatEffect(constant, entry, 2, store);
        near(ability.getSkill(entry.mSkill).getBase(), constant.getSkill(entry.mSkill).getBase() - 2,
            "Ability Damage Skill did not share the stock base-value rule");
        near(ability.getSkill(entry.mSkill).getDamage(), 0, "Ability Damage Skill added temporary damage");
        entry.mEffectID = ESM::MagicEffect::RestoreSkill;
        applyPermanentStatEffect(constant, entry, 1000, store);
        near(constant.getSkill(entry.mSkill).getDamage(), 0, "Passive Restore Skill exceeded its damage floor");
        entry.mEffectID = ESM::MagicEffect::DamageAttribute; entry.mSkill = {}; entry.mAttribute = ESM::Attribute::Willpower;
        applyPermanentStatEffect(constant, entry, 2, store);
        entry.mEffectID = ESM::MagicEffect::RestoreAttribute;
        applyPermanentStatEffect(constant, entry, 1000, store);
        near(constant.getAttribute(entry.mAttribute).getDamage(), 0, "Passive Restore Attribute exceeded its damage floor");
    }

    void passiveSelfRules()
    {
        MWWorld::ESMStore store; content(store);
        // All built-in IDs must have a connected passive handler, including ignored actor object effects.
        for (int index = 0; index < ESM::MagicEffect::Length; ++index)
        {
            const auto id = ESM::MagicEffect::indexToRefId(index);
            ESM::MagicEffect magic; magic.blank(); magic.mId = id;
            const bool attribute = id == ESM::MagicEffect::FortifyAttribute || id == ESM::MagicEffect::DrainAttribute
                || id == ESM::MagicEffect::DamageAttribute || id == ESM::MagicEffect::RestoreAttribute || id == ESM::MagicEffect::AbsorbAttribute;
            const bool skill = id == ESM::MagicEffect::FortifySkill || id == ESM::MagicEffect::DrainSkill
                || id == ESM::MagicEffect::DamageSkill || id == ESM::MagicEffect::RestoreSkill || id == ESM::MagicEffect::AbsorbSkill;
            magic.mData.mFlags = (attribute ? ESM::MagicEffect::TargetAttribute : 0) | (skill ? ESM::MagicEffect::TargetSkill : 0);
            store.overrideRecord(magic);
            ESM::ENAMstruct entry{id, skill ? ESM::Skill::Alteration : ESM::RefId{},
                attribute ? ESM::Attribute::Willpower : ESM::RefId{}, ESM::RT_Self, 7, 9, 2, 2};
            ESM::Spell ability; ability.blank(); ability.mData.mType = ESM::Spell::ST_Ability;
            ability.mEffects.populate({entry});
            ESM::Enchantment constant; constant.blank(); constant.mId = ESM::RefId::stringRefId("passive_all_" + std::to_string(index));
            constant.mData.mType = ESM::Enchantment::ConstantEffect; constant.mEffects = ability.mEffects; store.insertStatic(constant);
            const auto prepared = preparePassiveActorEffects(ability, store, true, true);
            const auto equipped = prepareConstantEffects(constant.mId, store, true, true);
            require(prepared && equipped && prepared->effects.front().mEffectID == id
                && prepared->effects.front().mDuration == 0 && prepared->effects.front().mArea == 0,
                ("Passive built-in has no handler: " + id.toDebugString()).c_str());
            ability.mEffects.mList.front().mData.mMagnMax = MaximumMagicMagnitude + 1;
            require(!preparePassiveActorEffects(ability, store, true, true), "Passive bounds bypassed");
        }
    }

    void sourceLimits()
    {
        MWWorld::ESMStore store; content(store);
        auto source = spell("large source", ESM::MagicEffect::RestoreHealth, ESM::RT_Target);
        source.mEffects.mList.resize(MaximumNativeMagicSourceEffects, source.mEffects.mList.front());
        for (auto& entry : source.mEffects.mList)
        {
            entry.mData.mArea = MaximumMagicArea;
            entry.mData.mDuration = MaximumMagicDuration;
            entry.mData.mMagnMin = entry.mData.mMagnMax = MaximumMagicMagnitude;
        }
        source.mEffects.updateIndexes();
        const auto prepare = [&] { return prepareInstantEffects(source.mEffects, store, true, true); };
        const auto plan = prepare();
        require(plan && plan->effects.size() == MaximumNativeMagicSourceEffects,
            "Declared maximum source dimensions rejected");
        source.mEffects.mList.push_back(source.mEffects.mList.front());
        require(!prepare(), "Oversized source admitted"); source.mEffects.mList.pop_back();
        for (auto field : {&ESM::ENAMstruct::mArea, &ESM::ENAMstruct::mDuration, &ESM::ENAMstruct::mMagnMax})
        {
            const auto old = source.mEffects.mList.front().mData.*field;
            source.mEffects.mList.front().mData.*field = old + 1;
            require(!prepare(), "Oversized effect dimension admitted");
            source.mEffects.mList.front().mData.*field = old;
        }
        require(prepare().has_value(), "Rejected dimensions changed subsequent preparation");
    }

    void crimePersuasionAndTargetingRules()
    {
        MWWorld::ESMStore store; content(store);
        const auto setInt = [&](const char* name, int value) {
            ESM::GameSetting record;
            record.blank(); record.mId = id(name); record.mValue.setType(ESM::VT_Int);
            record.mValue.setInteger(value);
            if (store.get<ESM::GameSetting>().search(record.mId)) store.overrideRecord(record);
            else store.insertStatic(record);
        };
        setInt("iCrimeKilling", 1000);
        setInt("iCrimeAttack", 40);
        setInt("iCrimePickPocket", 25);
        setInt("iCrimeTresspass", 5);
        setInt("iDispTresspass", -20);
        setInt("iFightTrespass", 25);
        setInt("iFightPickpocket", 25);
        setInt("iDispAttackMod", -50);
        setInt("iFightAttacking", 50);
        setInt("iFightAttack", 100);
        setInt("iDispKilling", -50);
        setInt("iFightKilling", 100);
        setInt("iCrimeThreshold", 1000);
        setInt("iCrimeThresholdMultiplier", 5);
        setInt("iDaysinPrisonMod", 100);
        setting(store, "fCrimeStealing", 1.f);
        setting(store, "fDispStealing", -0.5f);
        setting(store, "fFightStealing", 1.f);
        setting(store, "fDispPickPocketMod", -20.f);
        setting(store, "fDispAttacking", -100.f);
        setting(store, "fPersonalityMod", 5.f);
        setting(store, "fLevelMod", 2.f);
        setting(store, "fReputationMod", 1.f);
        setting(store, "fLuckMod", 10.f);
        setting(store, "fBribe10Mod", 35.f);
        setting(store, "fBribe100Mod", 75.f);
        setting(store, "fBribe1000Mod", 150.f);
        setting(store, "iPerMinChance", 5.f);
        setting(store, "iPerMinChange", 5.f);
        setting(store, "fPerTempMult", 1.f);
        setting(store, "fPerDieRollMult", 0.3f);

        const auto& gmst = store.get<ESM::GameSetting>();
        const auto murder = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::Murder);
        require(murder.bounty == 1000 && murder.bystanderFight == 100 && !murder.appliesDisp, "Murder tariff mismatch");
        const auto assault = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::Assault);
        require(assault.bounty == 40 && assault.victimFight == 100 && assault.bystanderFight == 50
                && assault.permanentVictimDisp, "Assault tariff mismatch");
        const auto theft = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::Theft, 75);
        require(theft.bounty == 75 && theft.bystanderFight == 75 && theft.appliesDisp, "Theft tariff mismatch");
        const auto lockpick = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::Trespassing);
        require(lockpick.bounty == 5 && lockpick.bystanderFight == 25, "Lockpick tariff mismatch");
        const auto bed = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::SleepingInOwnedBed);
        require(bed.bounty == 5 && bed.bystanderFight == 25, "Owned bed tariff mismatch");
        const auto pickpocket = MWMechanics::crimeTariff(gmst, MWMechanics::CrimeOffense::Pickpocket);
        require(pickpocket.bounty == 25 && pickpocket.victimFight == 100 && pickpocket.permanentVictimDisp,
            "Pickpocket tariff mismatch");

        const auto guardThresholds = MWMechanics::crimeGuardThresholds(gmst);
        require(guardThresholds.arrestThreshold == 1000 && guardThresholds.killThreshold == 5000
                && guardThresholds.daysInPrisonMod == 100, "Guard threshold mismatch");
        require(MWMechanics::jailDaysForBounty(0, 100) == 1 && MWMechanics::jailDaysForBounty(100, 100) == 1
                && MWMechanics::jailDaysForBounty(150, 100) == 1 && MWMechanics::jailDaysForBounty(250, 100) == 2,
            "Jail days calculation mismatch");
        require(MWMechanics::witnessFightBoost(30, 100, 100, 0.f, 0.f) == 70
                && MWMechanics::witnessFightBoost(30, 0, 100, 0.f, 0.f) == 0,
            "Witness fight boost mismatch");

        std::array<float, ESM::Skill::Length> skills{};
        skills.fill(30.f);
        Misc::Rng::Generator rng{42};
        const auto jailChanges = MWMechanics::rollJailSkillChanges(10, skills, rng);
        int totalPos = 0, totalNeg = 0;
        for (const auto& change : jailChanges)
        {
            const auto skillId = ESM::Skill::indexToRefId(change.skillIndex);
            if (skillId == ESM::Skill::Sneak || skillId == ESM::Skill::Security)
            {
                require(change.delta > 0, "Sneak/Security lost skill in jail");
                totalPos += change.delta;
            }
            else
            {
                require(change.delta < 0, "Non-thief skill gained in jail");
                totalNeg += -change.delta;
            }
        }
        require(totalPos + totalNeg == 10, "Jail skill changes did not total sentence days");

        MWMechanics::NpcStats thief(store), target(store);
        initialize(thief); initialize(target);
        thief.getSkill(ESM::Skill::Sneak).setBase(5.f);
        target.getSkill(ESM::Skill::Sneak).setBase(95.f);
        Misc::Rng::Generator ppRng{7};
        int detectedCount = 0;
        for (int i = 0; i < 20; ++i)
            if (MWMechanics::pickpocketDetected(thief, 1.f, target, 1.f, 50.f, 5, 75, ppRng))
                ++detectedCount;
        require(detectedCount > 10, "High-value pickpocket by novice thief was not mostly detected");

        Misc::Rng::Generator persRng{11};
        const auto admire = MWMechanics::evaluatePersuasion(
            target, 1.f, thief, 1.f, 50, MWMechanics::PersuasionKind::Admire, gmst, persRng);
        require(admire.tempChange != 0 || admire.permChange != 0, "Admire produced zero disposition effect");
        const auto taunt = MWMechanics::evaluatePersuasion(
            target, 1.f, thief, 1.f, 50, MWMechanics::PersuasionKind::Taunt, gmst, persRng);
        require(taunt.tempChange <= 0 && taunt.permChange <= 0, "Taunt raised disposition");

        require(MWMechanics::werewolfFearFlee(3, true, 5) && !MWMechanics::werewolfFearFlee(5, true, 5)
                && !MWMechanics::werewolfFearFlee(3, false, 5), "Werewolf fear flee threshold mismatch");
        const auto led = MWMechanics::aimDirToMovingTarget({ 0.f, 100.f, 0.f }, { 50.f, 0.f, 0.f }, 200.f);
        require(led[0] > 0.f && led[1] > 0.f, "Moving target lead did not aim ahead of target velocity");
    }

    void actorAiStateAndHelpers()
    {
        MWWorld::ESMStore store; content(store);
        ESM::NPC guard; guard.blank(); guard.mId = id("unit_guard_01"); guard.mClass = id("Guard");
        guard.mRace = id("Imperial"); guard.mAiData.mHello = 30; guard.mAiData.mFight = 30;
        guard.mAiData.mFlee = 0; guard.mAiData.mAlarm = 100;
        store.insertStatic(guard);
        ESM::NPC citizen; citizen.blank(); citizen.mId = id("unit_citizen_01"); citizen.mClass = id("Commoner");
        citizen.mRace = id("Imperial"); citizen.mAiData.mHello = 40; citizen.mAiData.mFight = 20;
        citizen.mAiData.mFlee = 50; citizen.mAiData.mAlarm = 50;
        store.insertStatic(citizen);
        require(isGuardRecord(&guard) && isGuardRef(store, guard.mId), "Guard class not recognized");
        require(!isGuardRecord(&citizen) && !isGuardRef(store, citizen.mId), "Non-guard misidentified as guard");

        ActorAiState ai;
        seedActorAiFromRecord(ai, 1001, store, guard.mId);
        require(ai.settingsInitialized && effectiveAlarm(ai) == 100 && effectiveFight(ai, 1) == 30,
            "ActorAiState seeding mismatch");
        auto& pp = ai.ensurePlayer(7);
        pp.fightBoost = 60;
        require(effectiveFight(ai, 7) == 90 && effectiveFight(ai, 8) == 30,
            "Per-player fightBoost leaked across players");

        uint32_t rng = 12345;
        const bool first = checkCachedAwareness(pp, 50, 100, rng);
        const uint32_t rngAfterFirst = rng;
        const bool cached = checkCachedAwareness(pp, 50, 150, rng);
        require(cached == first && rng == rngAfterFirst, "Awareness cache did not hold for 5 seconds");
        (void)checkCachedAwareness(pp, 50, 300, rng);
        require(rng != rngAfterFirst, "Awareness cache did not refresh after 150 ticks");

        bool tracking = false; float hy = 0.f, hp = 0.f;
        computeHeadTracking({ 0.f, 0.f, 0.f }, 0.f, { 100.f, 100.f, 20.f }, tracking, hy, hp);
        require(tracking && hy > 0.1f && std::isfinite(hp), "Head tracking failed to turn toward target");
        computeHeadTracking({ 0.f, 0.f, 0.f }, 0.f, { 0.f, -200.f, 0.f }, tracking, hy, hp);
        require(!tracking, "Head tracking tracked target directly behind actor");

        const std::array<std::tuple<uint64_t, std::array<float, 3>, float>, 1> peers{
            std::tuple<uint64_t, std::array<float, 3>, float>{ 2002, { 5.f, 30.f, 0.f }, 24.f }
        };
        const auto avoid = computeCrowdAvoidance(1001, { 0.f, 0.f, 0.f }, 0.f, peers);
        require(avoid.has_value() && (*avoid)[0] < 0.f, "Crowd avoidance did not steer away from forward peer");

        const auto backup = computeCombatTacticalDestination({ 0.f, 0.f, 0.f }, { 0.f, 120.f, 0.f }, true, 3, 250.f);
        require(backup.has_value() && (*backup)[1] < 0.f, "Ranged tactical backup did not retreat away from enemy");
        const auto sidestep = computeCombatTacticalDestination({ 0.f, 0.f, 0.f }, { 0.f, 100.f, 0.f }, false, 1, 90.f);
        require(sidestep.has_value() && std::abs((*sidestep)[0]) > 10.f, "Melee sidestep produced no lateral offset");

        AiPackageEntry escort{};
        escort.kind = AiPackageKind::Escort; escort.durationHours = 2.f;
        ai.pushPackage(escort);
        fastForwardActorAi(ai, 3.f);
        require(ai.packages.empty(), "Fast-forward did not expire completed timed AI package");

        // Combat potion selection (Restore Health when low health)
        ESM::Potion healPotion; healPotion.blank(); healPotion.mId = id("p_restore_health_s");
        healPotion.mEffects.populate({ { ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 10, 5, 5 } });
        store.insertStatic(healPotion);
        MWMechanics::NpcStats wounded(store); initialize(wounded);
        auto hpStat = wounded.getHealth(); hpStat.setBase(100.f); hpStat.setCurrent(25.f); wounded.setHealth(hpStat);
        const std::array<AiMagicPotion, 1> potions{ AiMagicPotion{ { 1, 0 }, &healPotion } };
        const auto chosen = prepareAiPotionUse({ wounded, nullptr }, potions, {}, store);
        require(chosen.has_value() && chosen->recordId == healPotion.mId, "Wounded NPC failed to pick Restore Health potion");

        // Generalized Voice line selection
        ESM::Dialogue voice; voice.blank(); voice.mId = id("Hello"); voice.mStringId = "Hello";
        voice.mType = ESM::Dialogue::Voice;
        ESM::DialInfo line; line.blank(); line.mId = id("imp_hello_1");
        line.mRace = id("Imperial"); line.mSound = "vo\\i\\m\\Hlo_IM001.mp3";
        line.mResponse = "Move along, citizen.";
        voice.mInfo.push_back(line);
        const std::array<ESM::Dialogue, 1> voices{ voice };
        const auto spoken = selectActorVoiceLine(&guard, voices, "Hello", 50, rng);
        require(spoken.has_value() && spoken->soundPath == "vo\\i\\m\\Hlo_IM001.mp3"
                && spoken->subtitle == "Move along, citizen.", "Voice line selection mismatch");
    }

}

TES3MP_TEST_CASE("native.unit.ai_magic.actor_ai_state") { actorAiStateAndHelpers(); }
TES3MP_TEST_CASE("native.unit.ai_magic.crime_persuasion_targeting") { crimePersuasionAndTargetingRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.source_limits") { sourceLimits(); }
TES3MP_TEST_CASE("native.unit.ai_magic.awareness_rules") { awarenessRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.mixed_passive_rules") { mixedPassiveRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.passive_stat_rules") { passiveStatRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.passive_self_rules") { passiveSelfRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.condition_rules") { conditionRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.ai_disposition_rules") { aiDispositionRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.effect_family_rules") { effectFamilyRules(); }
TES3MP_TEST_CASE("native.unit.ai_magic.concealment") { concealment(); }
TES3MP_TEST_CASE("native.unit.ai_magic.interference") { interference(); }
TES3MP_TEST_CASE("native.unit.ai_magic.weapons") { weapons(); }
TES3MP_TEST_CASE("native.unit.ai_magic.expanded_effects") { expandedEffects(); }
TES3MP_TEST_CASE("native.unit.ai_magic.stat_drains") { statDrains(); }
TES3MP_TEST_CASE("native.unit.ai_magic.combat_modifiers") { combatModifiers(); }
TES3MP_TEST_CASE("native.unit.ai_magic.selection") { selection(); }
TES3MP_TEST_CASE("native.unit.ai_magic.rejection") { rejection(); }
TES3MP_TEST_CASE("native.unit.ai_magic.launch") { launch(); }
TES3MP_TEST_CASE("native.unit.ai_magic.items") { items(); }
