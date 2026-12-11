#include "filter.hpp"

#include <components/compiler/locals.hpp>
#include <components/esm/refid.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadfact.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadskil.hpp>

#include "../mwbase/dialoguemanager.hpp"
#include "../mwbase/environment.hpp"
#include "../mwbase/journal.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/scriptmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/inventorystore.hpp"

#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/magiceffects.hpp"
#include "../mwmechanics/npcstats.hpp"

#include "selectwrapper.hpp"
#include "../mwscript/interpretercontext.hpp"
#include "../mwscript/dialoguestate.hpp"

namespace
{
    bool isStagedPlayerStat(ESM::DialogueCondition::Function function)
    {
        using Condition = ESM::DialogueCondition;
        return (function >= Condition::Function_PcBlock && function <= Condition::Function_PcHandToHand)
            || function == Condition::Function_PcStrength
            || (function >= Condition::Function_PcIntelligence && function <= Condition::Function_PcLuck)
            || function == Condition::Function_PcHealth || function == Condition::Function_PcMagicka
            || function == Condition::Function_PcFatigue || function == Condition::Function_PcHealthPercent;
    }

    bool matchesStaticFilters(const MWDialogue::SelectWrapper& select, const MWWorld::Ptr& actor)
    {
        const ESM::RefId selectId = select.getId();
        if (select.getFunction() == ESM::DialogueCondition::Function_NotId)
            return actor.getCellRef().getRefId() != selectId;
        if (actor.getClass().isNpc())
        {
            if (select.getFunction() == ESM::DialogueCondition::Function_NotFaction)
                return actor.getClass().getPrimaryFaction(actor) != selectId;
            else if (select.getFunction() == ESM::DialogueCondition::Function_NotClass)
                return actor.get<ESM::NPC>()->mBase->mClass != selectId;
            else if (select.getFunction() == ESM::DialogueCondition::Function_NotRace)
                return actor.get<ESM::NPC>()->mBase->mRace != selectId;
        }
        return true;
    }

    bool matchesStaticFilters(const ESM::DialInfo& info, const MWWorld::Ptr& actor)
    {
        for (const auto& select : info.mSelects)
        {
            MWDialogue::SelectWrapper wrapper = select;
            if (wrapper.getType() == MWDialogue::SelectWrapper::Type_Boolean)
            {
                if (!wrapper.selectCompare(matchesStaticFilters(wrapper, actor)))
                    return false;
            }
            else if (wrapper.getType() == MWDialogue::SelectWrapper::Type_Inverted)
            {
                if (!matchesStaticFilters(wrapper, actor))
                    return false;
            }
            else if (wrapper.getType() == MWDialogue::SelectWrapper::Type_Numeric)
            {
                if (wrapper.getFunction() == ESM::DialogueCondition::Function_Local)
                {
                    const ESM::RefId& scriptName = actor.getClass().getScript(actor);
                    if (scriptName.empty())
                        return false;
                    const Compiler::Locals& localDefs
                        = MWBase::Environment::get().getScriptManager()->getLocals(scriptName);
                    char type = localDefs.getType(wrapper.getName());
                    if (type == ' ')
                        return false; // script does not have a variable of this name.
                }
            }
        }
        return true;
    }
}

bool MWDialogue::Filter::testActor(const ESM::DialInfo& info) const
{
    bool isCreature = (mActor.getType() != ESM::NPC::sRecordId);

    // actor id
    if (!info.mActor.empty())
    {
        if (info.mActor != mActor.getCellRef().getRefId())
            return false;
    }
    else if (isCreature)
    {
        // Creatures must not have topics aside of those specific to their id
        return false;
    }

    // NPC race
    if (!info.mRace.empty())
    {
        if (isCreature)
            return true;

        MWWorld::LiveCellRef<ESM::NPC>* cellRef = mActor.get<ESM::NPC>();

        if (!(info.mRace == cellRef->mBase->mRace))
            return false;
    }

    // NPC class
    if (!info.mClass.empty())
    {
        if (isCreature)
            return true;

        MWWorld::LiveCellRef<ESM::NPC>* cellRef = mActor.get<ESM::NPC>();

        if (!(info.mClass == cellRef->mBase->mClass))
            return false;
    }

    // NPC faction
    if (info.mFactionLess)
    {
        if (isCreature)
            return true;

        if (!mActor.getClass().getPrimaryFaction(mActor).empty())
            return false;
    }
    else if (!info.mFaction.empty())
    {
        if (isCreature)
            return true;

        if (!(mActor.getClass().getPrimaryFaction(mActor) == info.mFaction))
            return false;

        // check rank
        if (mActor.getClass().getPrimaryFactionRank(mActor) < info.mData.mRank)
            return false;
    }
    else if (info.mData.mRank != -1)
    {
        if (isCreature)
            return true;

        // Rank requirement, but no faction given. Use the actor's faction, if there is one.
        // check rank
        if (mActor.getClass().getPrimaryFactionRank(mActor) < info.mData.mRank)
            return false;
    }

    // Gender
    if (!isCreature)
    {
        MWWorld::LiveCellRef<ESM::NPC>* npc = mActor.get<ESM::NPC>();
        if (info.mData.mGender == ((npc->mBase->mFlags & ESM::NPC::Female) ? 0 : 1))
            return false;
    }

    return true;
}

bool MWDialogue::Filter::testPlayer(const ESM::DialInfo& info) const
{
    if (mScoped && !mScoped->dialogue.catalogue() && !mScoped->fullPlayerContext)
    {
        if (!info.mPcFaction.empty() || info.mData.mPCrank != -1)
            throw std::invalid_argument("Dialogue player factions are not staged");
        return info.mCell.empty() || Misc::StringUtils::ciStartsWith(mScoped->cellName, info.mCell.getRefIdString());
    }
    const MWWorld::Ptr player = mScoped ? MWWorld::Ptr{} : MWMechanics::getPlayer();
    const MWMechanics::NpcStats& stats = mScoped ? mScoped->script.getPlayerStats() : player.getClass().getNpcStats(player);

    // check player faction and rank
    if (!info.mPcFaction.empty())
    {
        std::map<ESM::RefId, int>::const_iterator iter = stats.getFactionRanks().find(info.mPcFaction);

        if (iter == stats.getFactionRanks().end())
            return false;

        // check rank
        if (iter->second < info.mData.mPCrank)
            return false;
    }
    else if (info.mData.mPCrank != -1)
    {
        // required PC faction is not specified but PC rank is; use speaker's faction
        std::map<ESM::RefId, int>::const_iterator iter
            = stats.getFactionRanks().find(mActor.getClass().getPrimaryFaction(mActor));

        if (iter == stats.getFactionRanks().end())
            return false;

        // check rank
        if (iter->second < info.mData.mPCrank)
            return false;
    }

    // check cell
    if (!info.mCell.empty())
    {
        // supports partial matches, just like getPcCell
        std::string_view playerCell = mScoped ? mScoped->cellName
            : MWBase::Environment::get().getWorld()->getCellName(player.getCell());
        if (!Misc::StringUtils::ciStartsWith(playerCell, info.mCell.getRefIdString()))
            return false;
    }

    return true;
}

bool MWDialogue::Filter::testSelectStructs(const ESM::DialInfo& info) const
{
    for (const auto& select : info.mSelects)
        if (!testSelectStruct(select))
            return false;

    return true;
}

bool MWDialogue::Filter::testDisposition(const ESM::DialInfo& info, bool invert) const
{
    bool isCreature = (mActor.getType() != ESM::NPC::sRecordId);

    if (isCreature)
        return true;

    int actorDisposition = mScoped ? mScoped->disposition
        : MWBase::Environment::get().getMechanicsManager()->getDerivedDisposition(mActor);
    // For service refusal, the disposition check is inverted. However, a value of 0 still means "always succeed".
    return invert ? (info.mData.mDisposition == 0 || actorDisposition < info.mData.mDisposition)
                  : (actorDisposition >= info.mData.mDisposition);
}

bool MWDialogue::Filter::testFunctionLocal(const MWDialogue::SelectWrapper& select) const
{
    const ESM::RefId& scriptName
        = mScoped && !mScoped->localScript.empty() ? mScoped->localScript : mActor.getClass().getScript(mActor);

    if (scriptName.empty())
        return false; // no script

    if (mScoped)
    {
        const auto value = mScoped->script.getDialogueLocal(scriptName, select.getName());
        return value && std::visit([&](const auto number) { return select.selectCompare(number); }, *value);
    }

    std::string name = select.getName();

    const Compiler::Locals& localDefs = MWBase::Environment::get().getScriptManager()->getLocals(scriptName);

    char type = localDefs.getType(name);

    if (type == ' ')
        return false; // script does not have a variable of this name.

    int index = localDefs.getIndex(name);
    if (index < 0)
        return false; // shouldn't happen, we checked that variable has a type above, so must exist

    const MWScript::Locals& locals = mActor.getRefData().getLocals();
    if (locals.isEmpty())
        return select.selectCompare(0);
    switch (type)
    {
        case 's':
            return select.selectCompare(static_cast<int>(locals.mShorts[index]));
        case 'l':
            return select.selectCompare(locals.mLongs[index]);
        case 'f':
            return select.selectCompare(locals.mFloats[index]);
    }

    throw std::logic_error("unknown local variable type in dialogue filter");
}

bool MWDialogue::Filter::testSelectStruct(const SelectWrapper& select) const
{
    const auto cataloguePlayerStat = [&] {
        if (!mScoped || (!mScoped->dialogue.catalogue() && !mScoped->fullPlayerContext)) return false;
        switch (select.getFunction())
        {
            case ESM::DialogueCondition::Function_PcLevel:
            case ESM::DialogueCondition::Function_PcGender:
            case ESM::DialogueCondition::Function_PcCrimeLevel:
            case ESM::DialogueCondition::Function_PcClothingModifier:
            case ESM::DialogueCondition::Function_PcReputation:
            case ESM::DialogueCondition::Function_PcCommonDisease:
            case ESM::DialogueCondition::Function_PcBlightDisease:
            case ESM::DialogueCondition::Function_PcCorprus:
            case ESM::DialogueCondition::Function_PcVampire:
            case ESM::DialogueCondition::Function_Reputation:
            case ESM::DialogueCondition::Function_NotCell:
            case ESM::DialogueCondition::Function_SameSex:
            case ESM::DialogueCondition::Function_SameRace:
            case ESM::DialogueCondition::Function_SameFaction:
            case ESM::DialogueCondition::Function_PcExpelled:
            case ESM::DialogueCondition::Function_FactionRankDifference:
            case ESM::DialogueCondition::Function_RankRequirement:
            case ESM::DialogueCondition::Function_FacReactionLowest:
            case ESM::DialogueCondition::Function_FacReactionHighest:
            case ESM::DialogueCondition::Function_Level:
            case ESM::DialogueCondition::Function_Health_Percent:
            case ESM::DialogueCondition::Function_Fight:
            case ESM::DialogueCondition::Function_Hello:
            case ESM::DialogueCondition::Function_Alarm:
            case ESM::DialogueCondition::Function_Flee:
            case ESM::DialogueCondition::Function_FriendHit:
            case ESM::DialogueCondition::Function_Alarmed:
            case ESM::DialogueCondition::Function_Attacked:
            case ESM::DialogueCondition::Function_Detected:
            case ESM::DialogueCondition::Function_ShouldAttack:
            case ESM::DialogueCondition::Function_Werewolf:
            case ESM::DialogueCondition::Function_PcWerewolfKills:
            case ESM::DialogueCondition::Function_CreatureTarget:
            case ESM::DialogueCondition::Function_Weather: return true;
            default: return false;
        }
    };
    if (mScoped && !isStagedPlayerStat(select.getFunction()) && !cataloguePlayerStat())
    {
        // Reject unknown services before any singleton read. Ordering and all
        // accepted comparisons below remain the stock filter implementation.
        switch (select.getFunction())
        {
            case ESM::DialogueCondition::Function_Global:
            case ESM::DialogueCondition::Function_Local:
            case ESM::DialogueCondition::Function_NotLocal:
            case ESM::DialogueCondition::Function_Journal:
            case ESM::DialogueCondition::Function_Item:
            case ESM::DialogueCondition::Function_Dead:
            case ESM::DialogueCondition::Function_Choice:
            case ESM::DialogueCondition::Function_TalkedToPc:
            case ESM::DialogueCondition::Function_NotId:
            case ESM::DialogueCondition::Function_NotFaction:
            case ESM::DialogueCondition::Function_NotClass:
            case ESM::DialogueCondition::Function_NotRace: break;
            default: throw std::invalid_argument("Dialogue filter lacks scoped service: function="
                + std::to_string(static_cast<int>(select.getFunction())));
        }
    }
    if (select.getFunction() == ESM::DialogueCondition::Function_Choice && mChoice == -1)
        // If not currently in a choice, we reject all conditions that test against choices.
        return false;

    if (select.getFunction() == ESM::DialogueCondition::Function_Weather)
    {
        if (mScoped)
        {
            if (!mScoped->weatherScriptId)
                return false;
        }
        else if (!(MWBase::Environment::get().getWorld()->isCellExterior()
            || MWBase::Environment::get().getWorld()->isCellQuasiExterior()))
            // Reject weather conditions in interior cells
            // Note that the original engine doesn't include the "|| isCellQuasiExterior()" check, which could be considered
            // a bug.
            return false;
    }

    switch (select.getType())
    {
        case SelectWrapper::Type_None:
            return true;
        case SelectWrapper::Type_Integer:
            return select.selectCompare(getSelectStructInteger(select));
        case SelectWrapper::Type_Numeric:
            return testSelectStructNumeric(select);
        case SelectWrapper::Type_Boolean:
            return select.selectCompare(getSelectStructBoolean(select));

        // We must not do the comparison for inverted functions (eg. Function_NotClass)
        case SelectWrapper::Type_Inverted:
            return getSelectStructBoolean(select);
    }

    return true;
}

bool MWDialogue::Filter::testSelectStructNumeric(const SelectWrapper& select) const
{
    switch (select.getFunction())
    {
        case ESM::DialogueCondition::Function_Global:
        {
            if (mScoped)
            {
                auto& script = mScoped->script;
                const auto kind = script.getGlobalType(select.getName());
                if (kind == ' ')
                {
                    if (mScoped->dialogue.catalogue()
                        && !script.getContent().get<ESM::Global>().search(ESM::RefId::stringRefId(select.getName())))
                        return true; // Match stock OpenMW: ignore filter if global does not exist in content.
                    throw std::invalid_argument("Dialogue global lacks story ownership: "
                        + std::string(select.getName()).substr(0, 128));
                }
                const auto value = kind == 'f' ? script.getGlobalFloat(select.getName())
                    : static_cast<float>(kind == 's' ? script.getGlobalShort(select.getName()) : script.getGlobalLong(select.getName()));
                return select.selectCompare(value);
            }
            const auto& world = MWBase::Environment::get().getWorld();
            if (world->getGlobalVariableType(select.getName()) == ' ')
                return true; // ignore this filter if the global doesn't exist
            // internally all globals are float :(
            return select.selectCompare(world->getGlobalFloat(select.getName()));
        }

        case ESM::DialogueCondition::Function_Local:
        {
            return testFunctionLocal(select);
        }

        case ESM::DialogueCondition::Function_NotLocal:
        {
            return !testFunctionLocal(select);
        }

        case ESM::DialogueCondition::Function_PcHealthPercent:
        {
            const auto player = mScoped ? MWWorld::Ptr{} : MWMechanics::getPlayer();
            const auto& stats = mScoped ? mScoped->script.getPlayerStats() : player.getClass().getCreatureStats(player);
            return select.selectCompare(
                static_cast<int>(stats.getHealth().getRatio() * 100));
        }

        case ESM::DialogueCondition::Function_PcMagicka:
        case ESM::DialogueCondition::Function_PcFatigue:
        case ESM::DialogueCondition::Function_PcHealth:
        {
            const auto player = mScoped ? MWWorld::Ptr{} : MWMechanics::getPlayer();
            const auto& stats = mScoped ? mScoped->script.getPlayerStats() : player.getClass().getCreatureStats(player);
            float value = stats.getDynamic(select.getArgument()).getCurrent();

            return select.selectCompare(value);
        }

        case ESM::DialogueCondition::Function_Health_Percent:
        {
            if (mScoped)
            {
                if (!mScoped->speakerStats)
                    throw std::invalid_argument("Dialogue speaker stats are not staged");
                return select.selectCompare(static_cast<int>(mScoped->speakerStats->getHealth().getRatio() * 100));
            }
            return select.selectCompare(
                static_cast<int>(mActor.getClass().getCreatureStats(mActor).getHealth().getRatio() * 100));
        }

        default:

            throw std::runtime_error("unknown numeric select function");
    }
}

int MWDialogue::Filter::getSelectStructInteger(const SelectWrapper& select) const
{
    // Scoped Journal/Choice/TalkedToPC need no physical player lookup.
    MWWorld::Ptr player = mScoped ? MWWorld::Ptr{} : MWMechanics::getPlayer();

    switch (select.getFunction())
    {
        case ESM::DialogueCondition::Function_Journal:
            return mScoped ? mScoped->dialogue.journalIndex(select.getId())
                : MWBase::Environment::get().getJournal()->getJournalIndex(select.getId());

        case ESM::DialogueCondition::Function_Item:
        {
            if (mScoped)
                return mScoped->script.itemCount(mScoped->script.resolveReferenceName("player"), select.getId());
            MWWorld::ContainerStore& store = player.getClass().getContainerStore(player);

            return store.count(select.getId());
        }

        case ESM::DialogueCondition::Function_Dead:

            return mScoped ? mScoped->script.deathCount(select.getId())
                           : MWBase::Environment::get().getMechanicsManager()->countDeaths(select.getId());

        case ESM::DialogueCondition::Function_Choice:

            return mChoice;

        case ESM::DialogueCondition::Function_Fight:
        case ESM::DialogueCondition::Function_Hello:
        case ESM::DialogueCondition::Function_Alarm:
        case ESM::DialogueCondition::Function_Flee:
        {
            int argument = select.getArgument();
            if (argument < 0 || argument > 3)
            {
                throw std::runtime_error("AiSetting index is out of range");
            }
            if (mScoped)
            {
                if (mScoped->speakerStats)
                    return mScoped->speakerStats->getAiSetting(static_cast<MWMechanics::AiSetting>(argument))
                        .getModified(false);
                if (mActor.getClass().isNpc())
                {
                    const auto& ai = mActor.get<ESM::NPC>()->mBase->mAiData;
                    return argument == 0 ? ai.mHello : argument == 1 ? ai.mFight : argument == 2 ? ai.mFlee : ai.mAlarm;
                }
                return 0;
            }

            return mActor.getClass()
                .getCreatureStats(mActor)
                .getAiSetting(static_cast<MWMechanics::AiSetting>(argument))
                .getModified(false);
        }
        case ESM::DialogueCondition::Function_PcStrength:
        case ESM::DialogueCondition::Function_PcIntelligence:
        case ESM::DialogueCondition::Function_PcWillpower:
        case ESM::DialogueCondition::Function_PcAgility:
        case ESM::DialogueCondition::Function_PcSpeed:
        case ESM::DialogueCondition::Function_PcEndurance:
        case ESM::DialogueCondition::Function_PcPersonality:
        case ESM::DialogueCondition::Function_PcLuck:
        {
            ESM::RefId attribute = ESM::Attribute::indexToRefId(select.getArgument());
            const auto& stats = mScoped ? mScoped->script.getPlayerStats() : player.getClass().getCreatureStats(player);
            return static_cast<int>(stats.getAttribute(attribute).getModified());
        }
        case ESM::DialogueCondition::Function_PcBlock:
        case ESM::DialogueCondition::Function_PcArmorer:
        case ESM::DialogueCondition::Function_PcMediumArmor:
        case ESM::DialogueCondition::Function_PcHeavyArmor:
        case ESM::DialogueCondition::Function_PcBluntWeapon:
        case ESM::DialogueCondition::Function_PcLongBlade:
        case ESM::DialogueCondition::Function_PcAxe:
        case ESM::DialogueCondition::Function_PcSpear:
        case ESM::DialogueCondition::Function_PcAthletics:
        case ESM::DialogueCondition::Function_PcEnchant:
        case ESM::DialogueCondition::Function_PcDestruction:
        case ESM::DialogueCondition::Function_PcAlteration:
        case ESM::DialogueCondition::Function_PcIllusion:
        case ESM::DialogueCondition::Function_PcConjuration:
        case ESM::DialogueCondition::Function_PcMysticism:
        case ESM::DialogueCondition::Function_PcRestoration:
        case ESM::DialogueCondition::Function_PcAlchemy:
        case ESM::DialogueCondition::Function_PcUnarmored:
        case ESM::DialogueCondition::Function_PcSecurity:
        case ESM::DialogueCondition::Function_PcSneak:
        case ESM::DialogueCondition::Function_PcAcrobatics:
        case ESM::DialogueCondition::Function_PcLightArmor:
        case ESM::DialogueCondition::Function_PcShortBlade:
        case ESM::DialogueCondition::Function_PcMarksman:
        case ESM::DialogueCondition::Function_PcMercantile:
        case ESM::DialogueCondition::Function_PcSpeechcraft:
        case ESM::DialogueCondition::Function_PcHandToHand:
        {
            ESM::RefId skill = ESM::Skill::indexToRefId(select.getArgument());
            const auto& stats = mScoped ? mScoped->script.getPlayerStats() : player.getClass().getNpcStats(player);
            return static_cast<int>(stats.getSkill(skill).getModified());
        }
        case ESM::DialogueCondition::Function_FriendHit:
        {
            if (mScoped)
            {
                const int hits = mScoped->speakerStats ? mScoped->speakerStats->getFriendlyHits() : 0;
                return hits > 4 ? 4 : hits;
            }
            int hits = mActor.getClass().getCreatureStats(mActor).getFriendlyHits();

            return hits > 4 ? 4 : hits;
        }

        case ESM::DialogueCondition::Function_PcLevel:

            return mScoped ? mScoped->script.getPlayerStats().getLevel() : player.getClass().getCreatureStats(player).getLevel();

        case ESM::DialogueCondition::Function_PcGender:

            return (mScoped ? mScoped->script.resolveReferenceName("player") : player).get<ESM::NPC>()->mBase->isMale() ? 0 : 1;

        case ESM::DialogueCondition::Function_PcClothingModifier:
        {
            if (mScoped)
            {
                if (!mScoped->clothingModifier) throw std::invalid_argument("Dialogue clothing value is not staged");
                return *mScoped->clothingModifier;
            }
            return clothingModifier(player.getClass().getInventoryStore(player));
        }

        case ESM::DialogueCondition::Function_PcCrimeLevel:

            return mScoped ? mScoped->script.getPlayerStats().getBounty() : player.getClass().getNpcStats(player).getBounty();

        case ESM::DialogueCondition::Function_RankRequirement:
        {
            const ESM::RefId& faction = mActor.getClass().getPrimaryFaction(mActor);
            if (faction.empty())
                return 0;

            if (mScoped)
            {
                const auto& stats = mScoped->script.getPlayerStats();
                const int rank = stats.getFactionRank(faction);
                if (rank < 0 || rank >= 9)
                    return 0;
                const auto* fact = mScoped->script.getContent().get<ESM::Faction>().search(faction);
                if (!fact)
                    return 0;
                int result = 0;
                if (stats.hasSkillsForRank(faction, rank + 1)
                    && stats.getAttribute(ESM::Attribute::indexToRefId(fact->mData.mAttribute[0])).getBase()
                        >= fact->mData.mRankData[rank + 1].mAttribute1
                    && stats.getAttribute(ESM::Attribute::indexToRefId(fact->mData.mAttribute[1])).getBase()
                        >= fact->mData.mRankData[rank + 1].mAttribute2)
                    result += 1;
                if (stats.getFactionReputation(faction) >= fact->mData.mRankData.at(rank + 1).mFactReputation)
                    result += 2;
                return result;
            }

            int rank = getFactionRank(player, faction);

            if (rank >= 9)
                return 0; // max rank

            int result = 0;

            if (hasFactionRankSkillRequirements(player, faction, rank + 1))
                result += 1;

            if (hasFactionRankReputationRequirements(player, faction, rank + 1))
                result += 2;

            return result;
        }

        case ESM::DialogueCondition::Function_Level:

            if (mScoped)
                return mScoped->speakerStats ? mScoped->speakerStats->getLevel()
                    : (mActor.getClass().isNpc() ? mActor.get<ESM::NPC>()->mBase->mNpdt.mLevel : 1);
            return mActor.getClass().getCreatureStats(mActor).getLevel();

        case ESM::DialogueCondition::Function_PcReputation:

            return mScoped ? mScoped->script.getPlayerStats().getReputation() : player.getClass().getNpcStats(player).getReputation();

        case ESM::DialogueCondition::Function_Weather:

            return mScoped ? *mScoped->weatherScriptId : MWBase::Environment::get().getWorld()->getCurrentWeatherScriptId();

        case ESM::DialogueCondition::Function_Reputation:
            if (!mActor.getClass().isNpc())
                return 0;
            if (mScoped)
            {
                if (!mScoped->speakerStats) throw std::invalid_argument("Dialogue speaker stats are not staged");
                return mScoped->speakerStats->getReputation();
            }
            return mActor.getClass().getNpcStats(mActor).getReputation();

        case ESM::DialogueCondition::Function_FactionRankDifference:
        {
            const ESM::RefId& faction = mActor.getClass().getPrimaryFaction(mActor);

            if (faction.empty())
                return 0;

            int rank = mScoped ? mScoped->script.getPlayerStats().getFactionRank(faction) : getFactionRank(player, faction);
            int npcRank = mActor.getClass().getPrimaryFactionRank(mActor);
            return rank - npcRank;
        }

        case ESM::DialogueCondition::Function_PcWerewolfKills:

            return mScoped ? mScoped->script.getPlayerStats().getWerewolfKills() : player.getClass().getNpcStats(player).getWerewolfKills();

        case ESM::DialogueCondition::Function_FacReactionLowest:
        case ESM::DialogueCondition::Function_FacReactionHighest:
        {
            bool low = select.getFunction() == ESM::DialogueCondition::Function_FacReactionLowest;

            const ESM::RefId& factionId = mActor.getClass().getPrimaryFaction(mActor);

            if (factionId.empty())
                return 0;

            int value = 0;

            if (mScoped)
            {
                const auto* fact = mScoped->script.getContent().get<ESM::Faction>().search(factionId);
                if (!fact)
                    return 0;
                const auto& playerStats = mScoped->script.getPlayerStats();
                for (const auto& [playerFaction, _] : playerStats.getFactionRanks())
                {
                    const auto found = fact->mReactions.find(playerFaction);
                    const int reaction = found == fact->mReactions.end() ? 0 : found->second;
                    if (low ? reaction < value : reaction > value)
                        value = reaction;
                }
                return value;
            }

            MWMechanics::NpcStats& playerStats = player.getClass().getNpcStats(player);

            std::map<ESM::RefId, int>::const_iterator playerFactionIt = playerStats.getFactionRanks().begin();
            for (; playerFactionIt != playerStats.getFactionRanks().end(); ++playerFactionIt)
            {
                int reaction = MWBase::Environment::get().getDialogueManager()->getFactionReaction(
                    factionId, playerFactionIt->first);
                if (low ? reaction < value : reaction > value)
                    value = reaction;
            }

            return value;
        }

        case ESM::DialogueCondition::Function_CreatureTarget:

        {
            if (mScoped)
                return 0;
            MWWorld::Ptr target;
            mActor.getClass().getCreatureStats(mActor).getAiSequence().getCombatTarget(target);
            if (!target.isEmpty())
            {
                if (target.getClass().isNpc() && target.getClass().getNpcStats(target).isWerewolf())
                    return 2;
                if (target.getType() == ESM::Creature::sRecordId)
                    return 1;
            }
        }
            return 0;

        default:

            throw std::runtime_error("unknown integer select function");
    }
}

bool MWDialogue::Filter::getSelectStructBoolean(const SelectWrapper& select) const
{
    MWWorld::Ptr player = mScoped ? MWWorld::Ptr{} : MWMechanics::getPlayer();

    switch (select.getFunction())
    {
        case ESM::DialogueCondition::Function_NotId:

            return mActor.getCellRef().getRefId() != select.getId();

        case ESM::DialogueCondition::Function_NotFaction:

            return mActor.getClass().getPrimaryFaction(mActor) != select.getId();

        case ESM::DialogueCondition::Function_NotClass:

            return !mActor.getClass().isNpc() || mActor.get<ESM::NPC>()->mBase->mClass != select.getId();

        case ESM::DialogueCondition::Function_NotRace:

            return !mActor.getClass().isNpc() || mActor.get<ESM::NPC>()->mBase->mRace != select.getId();

        case ESM::DialogueCondition::Function_NotCell:
        {
            std::string_view actorCell = mScoped ? mScoped->cellName
                : MWBase::Environment::get().getWorld()->getCellName(mActor.getCell());
            return !Misc::StringUtils::ciStartsWith(actorCell, select.getCellName());
        }
        case ESM::DialogueCondition::Function_SameSex:
        {
            if (!mActor.getClass().isNpc())
                return false;
            const auto resolvedPlayer = mScoped ? mScoped->script.resolveReferenceName("player") : player;
            return (resolvedPlayer.get<ESM::NPC>()->mBase->mFlags & ESM::NPC::Female)
                == (mActor.get<ESM::NPC>()->mBase->mFlags & ESM::NPC::Female);
        }
        case ESM::DialogueCondition::Function_SameRace:
        {
            if (!mActor.getClass().isNpc())
                return false;
            const auto resolvedPlayer = mScoped ? mScoped->script.resolveReferenceName("player") : player;
            return mActor.get<ESM::NPC>()->mBase->mRace == resolvedPlayer.get<ESM::NPC>()->mBase->mRace;
        }
        case ESM::DialogueCondition::Function_SameFaction:

            return (mScoped ? mScoped->script.getPlayerStats() : player.getClass().getNpcStats(player))
                .isInFaction(mActor.getClass().getPrimaryFaction(mActor));

        case ESM::DialogueCondition::Function_PcCommonDisease:

            return mScoped ? mScoped->script.getPlayerStats().hasCommonDisease() : player.getClass().getCreatureStats(player).hasCommonDisease();

        case ESM::DialogueCondition::Function_PcBlightDisease:

            return mScoped ? mScoped->script.getPlayerStats().hasBlightDisease() : player.getClass().getCreatureStats(player).hasBlightDisease();

        case ESM::DialogueCondition::Function_PcCorprus:

            return (mScoped ? mScoped->script.getPlayerStats() : player.getClass().getCreatureStats(player))
                       .getMagicEffects()
                       .getOrDefault(ESM::MagicEffect::Corprus)
                       .getMagnitude()
                != 0;

        case ESM::DialogueCondition::Function_PcExpelled:
        {
            const ESM::RefId& faction = mActor.getClass().getPrimaryFaction(mActor);

            if (faction.empty())
                return false;

            return (mScoped ? mScoped->script.getPlayerStats() : player.getClass().getNpcStats(player))
                .getExpelled(faction);
        }

        case ESM::DialogueCondition::Function_PcVampire:

            return (mScoped ? mScoped->script.getPlayerStats() : player.getClass().getCreatureStats(player))
                       .getMagicEffects()
                       .getOrDefault(ESM::MagicEffect::Vampirism)
                       .getMagnitude()
                > 0;

        case ESM::DialogueCondition::Function_TalkedToPc:

            return mTalkedToPlayer;

        case ESM::DialogueCondition::Function_Alarmed:

            return mScoped ? (mScoped->speakerStats ? mScoped->speakerStats->isAlarmed() : false)
                           : mActor.getClass().getCreatureStats(mActor).isAlarmed();

        case ESM::DialogueCondition::Function_Detected:

            return mScoped ? mScoped->playerDetected
                           : MWBase::Environment::get().getMechanicsManager()->awarenessCheck(player, mActor);

        case ESM::DialogueCondition::Function_Attacked:

            return mScoped ? (mScoped->speakerStats ? mScoped->speakerStats->getAttacked() : false)
                           : mActor.getClass().getCreatureStats(mActor).getAttacked();

        case ESM::DialogueCondition::Function_ShouldAttack:

            return mScoped ? mScoped->shouldAttack
                           : MWBase::Environment::get().getMechanicsManager()->isAggressive(mActor, MWMechanics::getPlayer());

        case ESM::DialogueCondition::Function_Werewolf:

            if (mScoped)
                return mActor.getClass().isNpc() && mScoped->speakerStats && mScoped->speakerStats->isWerewolf();
            return mActor.getClass().isNpc() && mActor.getClass().getNpcStats(mActor).isWerewolf();

        default:

            throw std::runtime_error("unknown boolean select function");
    }
}

int MWDialogue::Filter::getFactionRank(const MWWorld::Ptr& actor, const ESM::RefId& factionId) const
{
    MWMechanics::NpcStats& stats = actor.getClass().getNpcStats(actor);
    return stats.getFactionRank(factionId);
}

bool MWDialogue::Filter::hasFactionRankSkillRequirements(
    const MWWorld::Ptr& actor, const ESM::RefId& factionId, int rank) const
{
    if (!actor.getClass().getNpcStats(actor).hasSkillsForRank(factionId, rank))
        return false;

    const ESM::Faction& faction = *MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(factionId);

    MWMechanics::CreatureStats& stats = actor.getClass().getCreatureStats(actor);

    return stats.getAttribute(ESM::Attribute::indexToRefId(faction.mData.mAttribute[0])).getBase()
        >= faction.mData.mRankData[rank].mAttribute1
        && stats.getAttribute(ESM::Attribute::indexToRefId(faction.mData.mAttribute[1])).getBase()
        >= faction.mData.mRankData[rank].mAttribute2;
}

bool MWDialogue::Filter::hasFactionRankReputationRequirements(
    const MWWorld::Ptr& actor, const ESM::RefId& factionId, int rank) const
{
    MWMechanics::NpcStats& stats = actor.getClass().getNpcStats(actor);

    const ESM::Faction& faction = *MWBase::Environment::get().getESMStore()->get<ESM::Faction>().find(factionId);

    return stats.getFactionReputation(factionId) >= faction.mData.mRankData.at(rank).mFactReputation;
}

MWDialogue::Filter::Filter(const MWWorld::Ptr& actor, int choice, bool talkedToPlayer)
    : mActor(actor)
    , mChoice(choice)
    , mTalkedToPlayer(talkedToPlayer)
{
}

MWDialogue::Filter::Filter(const MWWorld::Ptr& actor, int choice, bool talkedToPlayer, const Scoped& context)
    : Filter(actor, choice, talkedToPlayer)
{
    const auto* execution = context.script.getExecutionContext();
    if (!execution || execution->ownership != MWScript::ExecutionContext::Ownership::Character
        || actor.isEmpty() || context.script.resolveReference({}) != actor
        || choice < -1 || context.disposition < 0 || context.disposition > 100)
        throw std::invalid_argument("Invalid scoped dialogue filter context");
    mScoped = &context;
}

MWDialogue::Filter::Response MWDialogue::Filter::search(
    const ESM::Dialogue& dialogue, const bool fallbackToInfoRefusal) const
{
    auto suitableInfos = list(dialogue, fallbackToInfoRefusal, false);

    if (suitableInfos.empty())
        return {};
    else
        return suitableInfos[0];
}

bool MWDialogue::Filter::couldPotentiallyMatch(const ESM::DialInfo& info) const
{
    if (mScoped) throw std::invalid_argument("Scoped potential dialogue matching is not admitted");
    return testActor(info) && matchesStaticFilters(info, mActor);
}

bool MWDialogue::Filter::matchesActor(const MWWorld::Ptr& actor, const ESM::DialInfo& info)
{
    return Filter(actor, -1, false).testActor(info);
}

int MWDialogue::Filter::clothingModifier(const MWWorld::InventoryStore& store)
{
    int value = 0;
    for (int i = 0; i <= 15; ++i) // everything except things held in hands and ammunition
    {
        const auto slot = store.getSlot(i);
        if (slot != store.end()) value += slot->getClass().getValue(*slot);
    }
    return value;
}

std::vector<MWDialogue::Filter::Response> MWDialogue::Filter::list(
    const ESM::Dialogue& dialogue, bool fallbackToInfoRefusal, bool searchAll, bool invertDisposition) const
{
    if (mScoped)
    {
        const bool greeting = mScoped->dialogue.catalogue() && dialogue.mType == ESM::Dialogue::Greeting;
        if (&dialogue != &mScoped->dialogue.record(dialogue.mId,
                greeting ? ESM::Dialogue::Greeting : ESM::Dialogue::Topic)
            || dialogue.mInfo.size() > (mScoped->dialogue.catalogue()
                ? MWScript::DialogueState::MaximumCatalogueInfos : MWScript::DialogueState::MaximumInfos))
            throw std::invalid_argument("Dialogue filter record lacks bounded story ownership");
        for (const auto& info : dialogue.mInfo)
            if (info.mSelects.size() > 16) throw std::invalid_argument("Dialogue select budget exceeded");
    }
    std::vector<MWDialogue::Filter::Response> infos;

    bool infoRefusal = false;

    // Iterate over topic responses to find a matching one
    for (const auto& info : dialogue.mInfo)
    {
        if (testActor(info) && testPlayer(info) && testSelectStructs(info))
        {
            if (testDisposition(info, invertDisposition))
            {
                infos.emplace_back(&dialogue, &info);
                if (!searchAll)
                    break;
            }
            else
                infoRefusal = true;
        }
    }

    if (infos.empty() && infoRefusal && fallbackToInfoRefusal)
    {
        // No response is valid because of low NPC disposition,
        // search a response in the topic "Info Refusal"

        const ESM::Dialogue& infoRefusalDialogue = mScoped
            ? mScoped->dialogue.record(ESM::RefId::stringRefId("Info Refusal"), ESM::Dialogue::Topic)
            : *MWBase::Environment::get().getESMStore()->get<ESM::Dialogue>().find(ESM::RefId::stringRefId("Info Refusal"));

        for (const auto& info : infoRefusalDialogue.mInfo)
            if (testActor(info) && testPlayer(info) && testSelectStructs(info)
                && testDisposition(info, invertDisposition))
            {
                infos.emplace_back(&infoRefusalDialogue, &info);
                if (!searchAll)
                    break;
            }
    }

    return infos;
}
