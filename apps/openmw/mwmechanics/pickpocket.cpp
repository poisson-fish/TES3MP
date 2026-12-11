#include "pickpocket.hpp"

#include <components/misc/rng.hpp>

#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "crimeresult.hpp"
#include "npcstats.hpp"

namespace MWMechanics
{

    Pickpocket::Pickpocket(const MWWorld::Ptr& thief, const MWWorld::Ptr& victim)
        : mThief(thief)
        , mVictim(victim)
    {
    }

    float Pickpocket::getChanceModifier(const MWWorld::Ptr& ptr, float add)
    {
        NpcStats& stats = ptr.getClass().getNpcStats(ptr);
        float agility = stats.getAttribute(ESM::Attribute::Agility).getModified();
        float luck = stats.getAttribute(ESM::Attribute::Luck).getModified();
        float sneak = static_cast<float>(ptr.getClass().getSkill(ptr, ESM::Skill::Sneak));
        return (add + 0.2f * agility + 0.1f * luck + sneak) * stats.getFatigueTerm();
    }

    bool Pickpocket::getDetected(float valueTerm)
    {
        const NpcStats& thiefStats = mThief.getClass().getNpcStats(mThief);
        const NpcStats& victimStats = mVictim.getClass().getNpcStats(mVictim);
        const auto& gmst = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>();
        const int iPickMinChance = gmst.find("iPickMinChance")->mValue.getInteger();
        const int iPickMaxChance = gmst.find("iPickMaxChance")->mValue.getInteger();
        auto& prng = MWBase::Environment::get().getWorld()->getPrng();
        return pickpocketDetected(thiefStats, thiefStats.getFatigueTerm(), victimStats, victimStats.getFatigueTerm(),
            valueTerm, iPickMinChance, iPickMaxChance, prng);
    }

    bool Pickpocket::pick(const MWWorld::Ptr& item, int count)
    {
        float stackValue = static_cast<float>(item.getClass().getValue(item) * count);
        float fPickPocketMod = MWBase::Environment::get()
                                   .getESMStore()
                                   ->get<ESM::GameSetting>()
                                   .find("fPickPocketMod")
                                   ->mValue.getFloat();
        float valueTerm = 10 * fPickPocketMod * stackValue;

        return getDetected(valueTerm);
    }

    bool Pickpocket::finish()
    {
        return getDetected(0.f);
    }

}
