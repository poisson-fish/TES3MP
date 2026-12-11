#ifndef OPENMW_MWMECHANICS_CRIMERESULT_H
#define OPENMW_MWMECHANICS_CRIMERESULT_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include <components/esm/attr.hpp>
#include <components/esm3/loadskil.hpp>
#include <components/misc/rng.hpp>

#include "aisetting.hpp"
#include "npcstats.hpp"

namespace MWMechanics
{
    enum class CrimeOffense : std::uint8_t
    {
        Theft = 0,
        Assault = 1,
        Murder = 2,
        Trespassing = 3,
        SleepingInOwnedBed = 4,
        Pickpocket = 5,
    };

    struct CrimeTariff
    {
        int bounty = 0;
        int bystanderDisp = 0;
        int victimDisp = 0;
        int bystanderFight = 0;
        int victimFight = 0;
        bool permanentVictimDisp = false;
        bool appliesDisp = true;
    };

    struct CrimeGuardThresholds
    {
        int arrestThreshold = 1000;
        int killThreshold = 5000;
        int daysInPrisonMod = 100;
    };

    // Keep reported crime tariffs bound to the winning OpenMW game settings.
    // The detached server actor tick and ordinary MechanicsManager share one source.
    template <class GameSettings>
    int reportedAssaultBounty(const GameSettings& settings)
    {
        return settings.find("iCrimeAttack")->mValue.getInteger();
    }

    template <class GameSettings>
    CrimeGuardThresholds crimeGuardThresholds(const GameSettings& settings)
    {
        const int threshold = settings.find("iCrimeThreshold")->mValue.getInteger();
        const int mult = settings.find("iCrimeThresholdMultiplier")->mValue.getInteger();
        const int daysMod = std::max(1, settings.find("iDaysinPrisonMod")->mValue.getInteger());
        return { threshold, threshold * mult, daysMod };
    }

    inline int jailDaysForBounty(int bounty, int daysInPrisonMod) noexcept
    {
        const int divisor = std::max(1, daysInPrisonMod);
        return std::max(1, bounty / divisor);
    }

    template <class GameSettings>
    CrimeTariff crimeTariff(const GameSettings& settings, CrimeOffense offense, int valueArg = 0)
    {
        CrimeTariff out;
        switch (offense)
        {
            case CrimeOffense::Trespassing:
            case CrimeOffense::SleepingInOwnedBed:
                out.bounty = settings.find("iCrimeTresspass")->mValue.getInteger();
                out.bystanderDisp = settings.find("iDispTresspass")->mValue.getInteger();
                out.victimDisp = out.bystanderDisp;
                out.bystanderFight = settings.find("iFightTrespass")->mValue.getInteger();
                out.victimFight = out.bystanderFight;
                out.appliesDisp = false;
                break;
            case CrimeOffense::Pickpocket:
                out.bounty = settings.find("iCrimePickPocket")->mValue.getInteger();
                out.bystanderDisp = static_cast<int>(settings.find("fDispPickPocketMod")->mValue.getFloat());
                out.victimDisp = out.bystanderDisp;
                out.bystanderFight = settings.find("iFightPickpocket")->mValue.getInteger();
                out.victimFight = out.bystanderFight * 4;
                out.permanentVictimDisp = true;
                break;
            case CrimeOffense::Assault:
                out.bounty = settings.find("iCrimeAttack")->mValue.getInteger();
                out.bystanderDisp = static_cast<int>(settings.find("iDispAttackMod")->mValue.getInteger());
                out.victimDisp = static_cast<int>(settings.find("fDispAttacking")->mValue.getFloat());
                out.bystanderFight = settings.find("iFightAttacking")->mValue.getInteger();
                out.victimFight = settings.find("iFightAttack")->mValue.getInteger();
                out.permanentVictimDisp = true;
                break;
            case CrimeOffense::Murder:
                out.bounty = settings.find("iCrimeKilling")->mValue.getInteger();
                out.bystanderDisp = settings.find("iDispKilling")->mValue.getInteger();
                out.victimDisp = out.bystanderDisp;
                out.bystanderFight = settings.find("iFightKilling")->mValue.getInteger();
                out.victimFight = out.bystanderFight;
                out.appliesDisp = false;
                break;
            case CrimeOffense::Theft:
            {
                const int arg = std::max(0, valueArg);
                out.bounty = std::max(1, static_cast<int>(arg * settings.find("fCrimeStealing")->mValue.getFloat()));
                out.bystanderDisp = static_cast<int>(settings.find("fDispStealing")->mValue.getFloat() * arg);
                out.victimDisp = out.bystanderDisp;
                out.bystanderFight = static_cast<int>(settings.find("fFightStealing")->mValue.getFloat() * arg);
                out.victimFight = out.bystanderFight;
                break;
            }
        }
        return out;
    }

    inline int witnessFightBoost(int baseFight, int alarm, int provocation, float distanceBias, float dispositionBias)
    {
        const int clampedFight = std::clamp(baseFight, 0, 100);
        const int clampedAlarm = std::clamp(alarm, 0, 100);
        const float raw = (static_cast<float>(provocation) + distanceBias + dispositionBias) * 0.01f
            * static_cast<float>(clampedAlarm);
        if (!std::isfinite(raw))
            return 0;
        const float term = std::clamp(raw, 0.f, static_cast<float>(100 - clampedFight));
        return static_cast<int>(term);
    }

    struct JailSkillChange
    {
        int skillIndex = 0;
        int delta = 0;
        int newBase = 0;
    };

    // Stock OpenMW jail skill progression (matches files/data-mw/scripts/omw/playerskillhandlers.lua):
    // each day in prison picks one of the 27 skills uniformly at random; Sneak and Security
    // gain +1 (up to 100), while all other 25 skills lose -1 (down to 0).
    inline std::vector<JailSkillChange> rollJailSkillChanges(
        int days, std::array<float, ESM::Skill::Length>& baseSkills, Misc::Rng::Generator& rng)
    {
        std::vector<JailSkillChange> changes;
        const int boundedDays = std::clamp(days, 0, 10000);
        const int sneakIdx = ESM::Skill::refIdToIndex(ESM::Skill::Sneak);
        const int securityIdx = ESM::Skill::refIdToIndex(ESM::Skill::Security);
        std::array<int, ESM::Skill::Length> netDelta{};
        for (int day = 0; day < boundedDays; ++day)
        {
            const int idx = Misc::Rng::rollDice(ESM::Skill::Length, rng);
            const bool gains = (idx == sneakIdx || idx == securityIdx);
            const int cur = static_cast<int>(baseSkills[idx]);
            const int next = gains ? std::min(100, cur + 1) : std::max(0, cur - 1);
            if (next != cur)
            {
                baseSkills[idx] = static_cast<float>(next);
                netDelta[idx] += (next - cur);
            }
        }
        for (int idx = 0; idx < ESM::Skill::Length; ++idx)
            if (netDelta[idx] != 0)
                changes.push_back({ idx, netDelta[idx], static_cast<int>(baseSkills[idx]) });
        return changes;
    }

    inline float pickpocketChanceModifier(float agility, float luck, float sneak, float fatigueTerm, float add = 0.f)
    {
        return (add + 0.2f * agility + 0.1f * luck + sneak) * fatigueTerm;
    }

    inline bool pickpocketDetected(const NpcStats& thiefStats, float thiefFatigueTerm, const NpcStats& victimStats,
        float victimFatigueTerm, float valueTerm, int iPickMinChance, int iPickMaxChance, Misc::Rng::Generator& rng)
    {
        const float pcSneak = thiefStats.getSkill(ESM::Skill::Sneak).getModified();
        const float x = pickpocketChanceModifier(thiefStats.getAttribute(ESM::Attribute::Agility).getModified(),
            thiefStats.getAttribute(ESM::Attribute::Luck).getModified(), pcSneak, thiefFatigueTerm, 0.f);
        const float y = pickpocketChanceModifier(victimStats.getAttribute(ESM::Attribute::Agility).getModified(),
            victimStats.getAttribute(ESM::Attribute::Luck).getModified(),
            victimStats.getSkill(ESM::Skill::Sneak).getModified(), victimFatigueTerm, valueTerm);
        float t = 2.f * x - y;
        const int roll = Misc::Rng::roll0to99(rng);
        const int minDiv = std::max(1, iPickMinChance);
        if (t < pcSneak / static_cast<float>(minDiv))
            return roll > static_cast<int>(pcSneak / static_cast<float>(minDiv));
        t = std::min(static_cast<float>(iPickMaxChance), t);
        return roll > static_cast<int>(t);
    }

    enum class PersuasionKind : std::uint8_t
    {
        Admire = 0,
        Intimidate = 1,
        Taunt = 2,
        Bribe10 = 3,
        Bribe100 = 4,
        Bribe1000 = 5,
    };

    struct PersuasionEvaluation
    {
        bool success = false;
        int tempChange = 0;
        int permChange = 0;
        int fightDelta = 0;
        int fleeDelta = 0;
    };

    template <class GameSettings>
    void computePersuasionRatings(const NpcStats& stats, float fatigueTerm, const GameSettings& gmst,
        float& rating1, float& rating2, float& rating3, bool player)
    {
        const float persTerm = stats.getAttribute(ESM::Attribute::Personality).getModified()
            / gmst.find("fPersonalityMod")->mValue.getFloat();
        const float luckTerm
            = stats.getAttribute(ESM::Attribute::Luck).getModified() / gmst.find("fLuckMod")->mValue.getFloat();
        const float repTerm = stats.getReputation() * gmst.find("fReputationMod")->mValue.getFloat();
        const float levelTerm = stats.getLevel() * gmst.find("fLevelMod")->mValue.getFloat();

        rating1 = (repTerm + luckTerm + persTerm + stats.getSkill(ESM::Skill::Speechcraft).getModified()) * fatigueTerm;
        if (player)
        {
            rating2 = rating1 + levelTerm;
            rating3 = (stats.getSkill(ESM::Skill::Mercantile).getModified() + luckTerm + persTerm) * fatigueTerm;
        }
        else
        {
            rating2 = (levelTerm + repTerm + luckTerm + persTerm + stats.getSkill(ESM::Skill::Speechcraft).getModified())
                * fatigueTerm;
            rating3 = (stats.getSkill(ESM::Skill::Mercantile).getModified() + repTerm + luckTerm + persTerm)
                * fatigueTerm;
        }
    }

    template <class GameSettings>
    PersuasionEvaluation evaluatePersuasion(const NpcStats& npcStats, float npcFatigueTerm, const NpcStats& playerStats,
        float playerFatigueTerm, int currentDisposition, PersuasionKind kind, const GameSettings& gmst,
        Misc::Rng::Generator& rng)
    {
        float npcR1 = 0.f, npcR2 = 0.f, npcR3 = 0.f;
        computePersuasionRatings(npcStats, npcFatigueTerm, gmst, npcR1, npcR2, npcR3, false);
        float playerR1 = 0.f, playerR2 = 0.f, playerR3 = 0.f;
        computePersuasionRatings(playerStats, playerFatigueTerm, gmst, playerR1, playerR2, playerR3, true);

        const float d = 1.f - 0.02f * std::abs(currentDisposition - 50);
        float target1 = d * (playerR1 - npcR1 + 50.f);
        float target2 = d * (playerR2 - npcR2 + 50.f);
        float bribeMod = 0.f;
        if (kind == PersuasionKind::Bribe10)
            bribeMod = gmst.find("fBribe10Mod")->mValue.getFloat();
        else if (kind == PersuasionKind::Bribe100)
            bribeMod = gmst.find("fBribe100Mod")->mValue.getFloat();
        else
            bribeMod = gmst.find("fBribe1000Mod")->mValue.getFloat();
        float target3 = d * (playerR3 - npcR3 + 50.f) + bribeMod;

        const float iPerMinChance = gmst.find("iPerMinChance")->mValue.getFloat();
        const float iPerMinChange = gmst.find("iPerMinChange")->mValue.getFloat();
        const float fPerDieRollMult = gmst.find("fPerDieRollMult")->mValue.getFloat();
        const float fPerTempMult = gmst.find("fPerTempMult")->mValue.getFloat();

        PersuasionEvaluation out;
        float x = 0.f;
        float y = 0.f;
        const int roll = Misc::Rng::roll0to99(rng);

        if (kind == PersuasionKind::Admire)
        {
            target1 = std::max(iPerMinChance, target1);
            out.success = (roll <= target1);
            const float c = std::floor(fPerDieRollMult * (target1 - roll));
            x = out.success ? std::max(iPerMinChange, c) : c;
        }
        else if (kind == PersuasionKind::Intimidate)
        {
            target2 = std::max(iPerMinChance, target2);
            out.success = (roll <= target2);
            const float r = (roll != target2) ? std::floor(target2 - roll) : 1.f;
            if (roll <= target2)
            {
                const float s = std::floor(r * fPerDieRollMult * fPerTempMult);
                out.fleeDelta = static_cast<int>(std::max(iPerMinChange, s));
                out.fightDelta = static_cast<int>(std::min(-iPerMinChange, -s));
            }
            const float c = -std::abs(std::floor(r * fPerDieRollMult));
            if (out.success)
            {
                if (std::abs(c) < iPerMinChange)
                {
                    x = iPerMinChange;
                    y = x;
                }
                else
                {
                    x = -std::floor(c * fPerTempMult);
                    y = c;
                }
            }
            else
            {
                x = std::floor(c * fPerTempMult);
                y = c;
            }
        }
        else if (kind == PersuasionKind::Taunt)
        {
            target1 = std::max(iPerMinChance, target1);
            out.success = (roll <= target1);
            const float c = std::abs(std::floor(target1 - roll));
            if (out.success)
            {
                const float s = c * fPerDieRollMult * fPerTempMult;
                out.fleeDelta = std::min(-static_cast<int>(iPerMinChange), static_cast<int>(-s));
                out.fightDelta = std::max(static_cast<int>(iPerMinChange), static_cast<int>(s));
            }
            x = std::floor(-c * fPerDieRollMult);
            if (out.success && std::abs(x) < iPerMinChange)
                x = -iPerMinChange;
        }
        else // Bribe
        {
            target3 = std::max(iPerMinChance, target3);
            out.success = (roll <= target3);
            const float c = std::floor((target3 - roll) * fPerDieRollMult);
            x = out.success ? std::max(iPerMinChange, c) : c;
        }

        if (kind == PersuasionKind::Intimidate)
        {
            out.tempChange = static_cast<int>(x);
            if (currentDisposition + out.tempChange > 100)
                out.tempChange = 100 - currentDisposition;
            else if (currentDisposition + out.tempChange < 0)
                out.tempChange = -currentDisposition;
            out.permChange = out.success ? -static_cast<int>(out.tempChange / fPerTempMult) : static_cast<int>(y);
        }
        else
        {
            out.tempChange = static_cast<int>(x * fPerTempMult);
            if (currentDisposition + out.tempChange > 100)
                out.tempChange = 100 - currentDisposition;
            else if (currentDisposition + out.tempChange < 0)
                out.tempChange = -currentDisposition;
            out.permChange = static_cast<int>(out.tempChange / fPerTempMult);
        }
        return out;
    }

    inline bool werewolfFearFlee(int actorLevel, bool enemyIsWerewolf, int iWereWolfLevelToAttack) noexcept
    {
        return enemyIsWerewolf && actorLevel < iWereWolfLevelToAttack;
    }

    // Shared stock moving-target lead calculation (from AiCombat::AimDirToMovingTarget).
    inline std::array<float, 3> aimDirToMovingTarget(
        const std::array<float, 3>& dirToTarget, const std::array<float, 3>& targetVelocity, float projSpeed) noexcept
    {
        const float distSq
            = dirToTarget[0] * dirToTarget[0] + dirToTarget[1] * dirToTarget[1] + dirToTarget[2] * dirToTarget[2];
        if (distSq <= 1e-6f || projSpeed <= 1e-3f)
            return dirToTarget;
        const float dist = std::sqrt(distSq);
        const float invDist = 1.f / dist;
        const std::array<float, 3> dirNorm{ dirToTarget[0] * invDist, dirToTarget[1] * invDist, dirToTarget[2] * invDist };
        // Cross(dirToTarget, (0, 0, 1)) = (dir.y, -dir.x, 0)
        const float perpLen = std::hypot(dirToTarget[1], dirToTarget[0]);
        const std::array<float, 3> perpNorm = perpLen > 1e-6f
            ? std::array<float, 3>{ dirToTarget[1] / perpLen, -dirToTarget[0] / perpLen, 0.f }
            : std::array<float, 3>{ 0.f, 0.f, 0.f };
        const float velPerp = targetVelocity[0] * perpNorm[0] + targetVelocity[1] * perpNorm[1];
        const float velDir
            = targetVelocity[0] * dirNorm[0] + targetVelocity[1] * dirNorm[1] + targetVelocity[2] * dirNorm[2];
        const float projVelDirSq = projSpeed * projSpeed - velPerp * velPerp;
        float tCollision = 0.f;
        if (projVelDirSq > 0.f)
        {
            const float denom = std::sqrt(projVelDirSq) - velDir;
            if (denom > 1e-3f)
            {
                const float vLen = std::sqrt(targetVelocity[0] * targetVelocity[0]
                    + targetVelocity[1] * targetVelocity[1] + targetVelocity[2] * targetVelocity[2]);
                float projDistDiff = dist;
                if (vLen > 1e-6f)
                {
                    const float dot = (dirToTarget[0] * targetVelocity[0] + dirToTarget[1] * targetVelocity[1]
                                          + dirToTarget[2] * targetVelocity[2])
                        / vLen;
                    projDistDiff = std::sqrt(std::max(0.f, distSq - dot * dot));
                }
                tCollision = std::clamp(projDistDiff / denom, 0.f, 5.f);
            }
        }
        return { dirToTarget[0] + targetVelocity[0] * tCollision, dirToTarget[1] + targetVelocity[1] * tCollision,
            dirToTarget[2] + targetVelocity[2] * tCollision };
    }
}

#endif
