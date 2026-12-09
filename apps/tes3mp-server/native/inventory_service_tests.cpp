#include "stock_actor_script.hpp"
#include <apps/openmw/mwworld/intervention.hpp>
#include <apps/openmw/mwclass/classes.hpp>
#include <apps/openmw/mwmechanics/objectmagic.hpp>
#include "placement_tests.hpp"
#include "environment.hpp"
#include "environment_tests.hpp"
#include <components/esm3/loadstat.hpp>
#include "inventory_service_tests.hpp"
#include <apps/openmw/mwmechanics/weapontype.hpp>
#include <apps/openmw/mwmechanics/airating.hpp>
#include "inventory_service.hpp"
#include "character_construction.hpp"
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadclas.hpp>
#include <components/esm3/loadbsgn.hpp>
#include "inventory_host.hpp"
#include "actor_campaign.hpp"
#include "magic_runtime.hpp"
#include "loadout.hpp"
#include <apps/openmw/tes3mp/remote_motion.hpp>
#include <chrono>
#include "test_allocations.hpp"
#include "../canonical_persistence_file.hpp"
#include "../inventory_command_binding.hpp"
#include "../interest_projection.hpp"
#include <tes3mp/server_command_reducer.hpp>
#include <tes3mp/client_session.hpp>
#include <tes3mp/protocol_frame.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwmechanics/spellutil.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwgui/inventoryitemmodel.hpp>
#include <apps/openmw/mwgui/sortfilteritemmodel.hpp>
#include <components/esm3/loadlevlist.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadspel.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadfact.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadclot.hpp>
#include <components/esm3/loadmisc.hpp>
#include <components/esm3/readerscache.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esm3/loadpgrd.hpp>
#include <components/esm3/formatversion.hpp>
#include <iostream>
#include <bit>
#include <cstring>
#include <apps/openmw/mwworld/placedrefid.hpp>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <tuple>

namespace TES3MP::ServerApp::Testing
{
    void nativeInventoryApplication(NativeInventoryService&, CanonicalPersistenceFile&, NativeEnvironmentService* = nullptr);
}

namespace TES3MP::Native::Testing
{
    namespace
    {
        void require(bool test, const char* message) { if (!test) throw std::runtime_error(message); }
        template<class T> T id(uint64_t value) { return T::fromValue(value).value(); }
        CanonicalServerState players(SessionGeneration generation = SessionGeneration::initial(), uint64_t first = 11, uint64_t second = 22)
        {
            const auto zero = Turn32::fromValue(0);
            const Transform transform(CellId::interior(id<CellSpaceId>(7)), Position3(0, 0, 0), Orientation3(zero, zero, zero));
            const std::array<CanonicalPlayerEntityState, 2> actors{{
                { id<PlayerId>(first), id<EntityId>(111), id<AppearanceId>(1), transform, LinearVelocity3(0, 0, 0),
                    EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial() },
                { id<PlayerId>(second), id<EntityId>(222), id<AppearanceId>(1), transform, LinearVelocity3(0, 0, 0),
                    EntityRevision::initial(), AuthorityEpoch::initial(), ServerTick::initial() } }};
            const std::array<CanonicalSessionProgress, 2> sessions{{
                { id<SessionId>(1), generation, id<PlayerId>(first), id<EntityId>(111), std::nullopt },
                { id<SessionId>(2), generation, id<PlayerId>(second), id<EntityId>(222), std::nullopt } }};
            return std::get<CanonicalServerState>(createCanonicalServerState(actors, sessions));
        }
        struct Clock final : MonotonicClock
        {
            uint64_t value = 0;
            MonotonicInstant now() const noexcept override { return MonotonicInstant::fromNanoseconds(value); }
        };
        ServerApp::InventoryCommandBinding bind(const CanonicalServerState& authority, const ClientInventoryTransactionCommand& input)
        {
            const auto decoded = std::get<ClientInventoryTransactionCommand>(decodeClientInventoryTransactionCommand(encodeClientInventoryTransactionCommand(input)));
            return ServerApp::InventoryCommandBinding::resolve(authority, input.sessionId, input.sessionGeneration, decoded).value();
        }
    }

    void checkCanonicalRuntime(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings, std::string_view effectFamily)
    {
        constexpr bool avoidance = true, traveler = true, melee = true, combat = true;
        constexpr bool lifecycle = true, spell = true, projectile = true, timed = true;
        constexpr bool area = false, playerTarget = false, collection = true, strike = false;
        constexpr bool knockout = false, defense = true, shield = false, effectLifecycle = true;
        constexpr bool constantEffects = false, generalConstants = false, durableCasters = false;
        constexpr bool actorCasts = false, automaticCasts = false, weaponCompetition = false;
        constexpr bool fullSelection = false, castLifecycle = false;
        constexpr std::string_view encounterProfile{};
        bool participantHits = false;
        constexpr bool weaponExecution = false, knockoutAnimation = true, zeroBase = false;
        constexpr bool interruptedCasts = false, deathHistory = false, statDrains = false;
        constexpr bool expandedEffects = false, reconnectCombat = false, playerCastLifecycle = true;
        constexpr bool castingInterference = false;
        bool wetMovement = false, deepMovement = false;
        uint32_t acquisitionBarrelIndex = 0;
        const bool dialogueDisposition = effectFamily == "dialogue-disposition";
        const bool dialogueJournal = effectFamily == "dialogue-journal";
        const bool storyEnable = effectFamily == "story-enable";
        const bool storyParties = effectFamily == "story-parties";
        const bool questAcquisition = effectFamily == "quest-acquisition";
        const bool storyWander = effectFamily == "story-wander";
        const bool npcBanks = storyWander || storyParties || questAcquisition || effectFamily == "story-npc-banks";
        const bool healthReads = npcBanks || effectFamily == "story-health";
        const bool fairOpportunities = healthReads || effectFamily == "story-opportunities";
        const bool lifeEvents = fairOpportunities || effectFamily == "story-life-events";
        const bool sourceWaits = lifeEvents || effectFamily == "story-source-waits";
        const bool storyActivity = npcBanks || effectFamily == "story-activities" || effectFamily == "story-departure";
        const bool escortActivity = npcBanks || effectFamily == "story-activities";
        const bool storyRelocationReturn = effectFamily == "story-relocation-return";
        const bool storyRelocation = storyRelocationReturn || effectFamily == "story-relocation";
        const bool storyReturn = storyRelocationReturn || storyEnable || effectFamily == "story-return";
        const bool storyEncounter = storyActivity || sourceWaits || storyReturn || storyRelocation || effectFamily == "story-encounter";
        const bool dialogueNpc = effectFamily == "dialogue-npc-state";
        const bool personalIntents = storyEncounter || dialogueNpc || dialogueJournal || dialogueDisposition || effectFamily == "dialogue-intents";
        const bool personalDialogue = personalIntents || effectFamily == "dialogue";
        const bool personalBanks = personalDialogue || effectFamily == "script-banks";
        const bool personalScheduling = personalBanks || effectFamily == "personal-scheduling";
        const bool personalScript = personalScheduling || effectFamily == "personal-state";
        const bool sharedScript = personalScript || effectFamily == "shared-script";
        const bool playerPhysics = sharedScript || effectFamily == "player-physics";
        const bool characterCreation = playerPhysics || effectFamily == "chargen-installer";
        const bool cellActors = characterCreation || effectFamily == "cell-actors";
        const bool worldCollision = effectFamily == "world-collision";
        const bool sneakDetection = effectFamily == "sneak-detection";
        const bool landingRecovery = effectFamily == "movement-fall";
        const bool jumpConsumers = landingRecovery || effectFamily == "movement-jumps";
        const bool harmfulPassives = effectFamily == "harmful-passives";
        const bool passiveSelf = effectFamily == "passive-self";
        const bool statPassives = effectFamily == "passive-stats";
        const bool mixedPassives = passiveSelf || statPassives || harmfulPassives || effectFamily == "mixed-passives";
        if (sneakDetection) effectFamily = "concealment";
        if (jumpConsumers) { effectFamily = "movement-effects"; deepMovement = true; wetMovement = false; }
        const bool genericTargets = !storyEncounter && (effectFamily == "target-recipients" || cellActors);
        const bool spellCompleteness = genericTargets || effectFamily == "spell-completeness";
        const bool committedBodies = spellCompleteness || effectFamily == "actor-bodies";
        const bool manualRespawn = effectFamily == "player-respawn";
        const bool playerLives = manualRespawn || effectFamily == "player-lives" || committedBodies;
        const bool summons = mixedPassives || playerLives || effectFamily.starts_with("summons-integrated");
        const auto summonProfile = effectFamily;
        const auto summonEffect = summonProfile == "summons-integrated-quadruped" ? ESM::MagicEffect::SummonClannfear
            : summonProfile == "summons-integrated-flying" ? ESM::MagicEffect::SummonWingedTwilight
            : (summonProfile == "summons-integrated-caster" || summonProfile == "summons-integrated-scheduling") ? ESM::MagicEffect::SummonStormAtronach
            : summonProfile == "summons-integrated-disease" ? ESM::MagicEffect::SummonBonewalker
            : summonProfile == "summons-integrated-ranged" ? ESM::MagicEffect::SummonSkeletalMinion
            : ESM::MagicEffect::SummonScamp;
        const bool boundLifecycleOnly = effectFamily == "bound-equipment-lifecycle" || summons;
        const bool boundEquipment = effectFamily == "bound-equipment" || boundLifecycleOnly;
        if (boundEquipment) { effectFamily = "player-travel"; participantHits = true; }
        const std::array boundEffects{ESM::MagicEffect::BoundDagger, ESM::MagicEffect::BoundLongsword,
            ESM::MagicEffect::BoundMace, ESM::MagicEffect::BoundBattleAxe, ESM::MagicEffect::BoundSpear,
            ESM::MagicEffect::BoundLongbow, ESM::MagicEffect::BoundCuirass, ESM::MagicEffect::BoundHelm,
            ESM::MagicEffect::BoundBoots, ESM::MagicEffect::BoundShield, ESM::MagicEffect::BoundGloves};
        std::array<bool, 11> boundBeastRestricted{};
        const bool objectTravel = genericTargets || passiveSelf || effectFamily == "object-travel";
        const bool objectSpells = effectFamily == "object-spells";
        const bool objectSoul = effectFamily == "object-soul" || playerLives;
        if (objectSoul) effectFamily = "player-travel";
        if (objectTravel) effectFamily = "player-travel";
        if (objectSpells) effectFamily = "door-magic";
        require(std::filesystem::create_directory(scratch), "NPC door scratch already exists");
        const bool npcRanged = effectFamily == "npc-ranged";
        const bool neighborCreature = effectFamily == "neighbor-creature" || objectSoul;
        const bool manyNeighbors = objectSpells || effectFamily == "neighbor-many" || effectFamily == "player-travel" || neighborCreature;
        const bool recoverableProjectile = npcRanged && encounterProfile.starts_with("recoverable-");
        const bool enchantedProjectile = npcRanged && (encounterProfile.starts_with("npc-enchanted-") || recoverableProjectile);
        const bool strikeProjectile = enchantedProjectile && !recoverableProjectile;
        const bool projectileNeighbors = npcRanged || effectFamily == "neighbor-projectiles"
            || effectFamily == "neighbor-expanded" || manyNeighbors;
        const bool neighborPhysics = effectFamily == "neighbor-physics"
            || effectFamily == "neighbor-pursuit"
            || effectFamily == "neighbor-disposition"
            || effectFamily == "neighbor-physics-deep"
            || (effectFamily == "movement-effects" && deepMovement && !wetMovement);
        const bool neighborCombat = effectFamily == "neighbor-combat" || neighborPhysics || projectileNeighbors;
        const size_t expectedNeighbors = effectFamily == "movement-effects" && deepMovement && !wetMovement
            ? 3u : neighborCombat ? 2u : 1u;
        const bool placementActors = effectFamily == "placement-actors" || neighborCombat;
        const bool neighborAi = effectFamily == "neighbor-ai" || placementActors;
        const bool socialLifecycle = objectSpells || effectFamily == "social-lifecycle" || effectFamily == "player-travel" || neighborAi;
        const bool aiDisposition = !objectSpells && effectFamily != "player-travel" && !npcRanged && encounterProfile != "bow-aim-flight"
            && (effectFamily == "ai-disposition" || socialLifecycle);
        const bool specialConditions = effectFamily == "special-conditions";
        const bool movementEffects = npcRanged || effectFamily == "movement-effects"
            || effectFamily == "door-magic" || neighborPhysics || aiDisposition
            || effectFamily == "ai-creature";
        const std::array familyEffects{ESM::MagicEffect::FireShield, ESM::MagicEffect::LightningShield,
            ESM::MagicEffect::FrostShield, ESM::MagicEffect::DamageAttribute, ESM::MagicEffect::RestoreAttribute,
            ESM::MagicEffect::DamageSkill, ESM::MagicEffect::RestoreSkill, ESM::MagicEffect::FortifyHealth,
            ESM::MagicEffect::FortifyMagicka, ESM::MagicEffect::FortifyFatigue, ESM::MagicEffect::FortifyMaximumMagicka};
        writePlacementFixtureModels(scratch, jumpConsumers ? 3000.f : summons ? 1000.f : 500.f);
        writeDoorFixtureModel(scratch);
        auto actorSettings = settings;
        if (interruptedCasts)
        {
            std::ifstream source(settings);
            std::string altered(std::istreambuf_iterator<char>{source}, {});
            const std::string prior = "uncapped damage fatigue = false";
            const auto at = altered.find(prior);
            require(at != std::string::npos, "Fatigue setting absent from interruption fixture");
            altered.replace(at, prior.size(), "uncapped damage fatigue = true");
            actorSettings = scratch / "interrupted-settings.cfg";
            std::ofstream(actorSettings) << altered;
        }
        if (effectLifecycle && strike)
        {
            std::ifstream source(settings);
            const std::string text(std::istreambuf_iterator<char>{source}, {});
            auto altered = text;
            const std::string prior = "enchanted weapons are magical = true";
            const auto at = altered.find(prior);
            require(at != std::string::npos, "Normal weapon setting absent from strike fixture");
            altered.replace(at, prior.size(), "enchanted weapons are magical = false");
            actorSettings = scratch / "normal-weapons.cfg";
            std::ofstream(actorSettings) << altered;
        }
        std::filesystem::create_directory(scratch / "openmw");
        std::filesystem::copy_file(config / "openmw.cfg", scratch / "openmw" / "openmw.cfg");
        std::array<BoundHitAnimations, 3> expectedHits;
        ESM::Weapon defenseWeapon;
        float defenseStrengthBase = 0, defenseStrengthMultiplier = 0;
        float drainMagickaMultiplier = 0;
        TES3MP::OpenMwMeleeSettings passiveSettings;
        float passiveMagickaMultiplier = 0;
        // Synthetic room/placements on the retained real loadout. NPC hull and
        // inventory mechanics come from OpenMW; this is not a published-mod proof.
        {
            const auto directory = config.string();
            const char* arguments[]{"npc-door-test", "--config", directory.c_str()};
            Loadout base(readLoadoutOptions(3, arguments));
            if (passiveSelf)
            {
                MWWorld::ESMStore rules;
                for (const auto& magic : base.store().get<ESM::MagicEffect>()) rules.insertStatic(magic);
                unsigned stockEffects = 0;
                for (int index = 0; index < ESM::MagicEffect::Length; ++index)
                {
                    const auto id = ESM::MagicEffect::indexToRefId(index);
                    const auto* magic = rules.get<ESM::MagicEffect>().search(id);
                    if (!magic) continue; // Empty stock selectors have no authored MGEF record.
                    ++stockEffects;
                    ESM::ENAMstruct entry{id, (magic->mData.mFlags & ESM::MagicEffect::TargetSkill) ? ESM::Skill::Alteration : ESM::RefId{},
                        (magic->mData.mFlags & ESM::MagicEffect::TargetAttribute) ? ESM::Attribute::Willpower : ESM::RefId{},
                        ESM::RT_Self, 7, 9, 2, 2};
                    auto ignored = entry; ignored.mRange = ESM::RT_Target;
                    ESM::Spell ability; ability.blank(); ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({ignored, entry});
                    ESM::Enchantment constant; constant.blank(); constant.mData.mType = ESM::Enchantment::ConstantEffect;
                    constant.mId = ESM::RefId::stringRefId("stock_passive_" + std::to_string(index)); constant.mEffects = ability.mEffects;
                    rules.insertStatic(constant);
                    const auto authored = preparePassiveActorEffects(ability, rules, true, true, true, true, true, true);
                    const auto equipped = prepareConstantEffects(constant.mId, rules, true, true, true, true, true, true, true, true);
                    require(authored && equipped && authored->effects.size() == 2 && equipped->effects.size() == 2
                        && authored->effects[1].mEffectID == id && authored->effects[1].mDuration == 0 && authored->effects[1].mArea == 0,
                        ("Stock passive behavior rejected: " + id.toDebugString()).c_str());
                }
                require(stockEffects >= 130, "Stock passive check lacks the base game's effect records");
                std::cout << "stock passive admission=" << stockEffects << " authored IDs, ability+constant, ignored ordinal+Self normalization\n";
            }

            auto npc = *base.store().get<ESM::NPC>().find(ESM::RefId::stringRefId("player"));
            npc.mId = ESM::RefId::stringRefId("npc_door_actor");
            npc.mScript = {};
            npc.mInventory.mList = {{1, ESM::RefId::stringRefId("common_shirt_01")}};
            std::array<ESM::Enchantment, 4> passiveEnchantments;
            std::array<ESM::Clothing, 4> passiveShirts;
            if (constantEffects)
            {
                for (int i = 0; i < 2; ++i)
                {
                    auto& enchantment = passiveEnchantments[size_t(i)];
                    enchantment.blank();
                    enchantment.mId = ESM::RefId::stringRefId(i ? "npc_passive_luck_b" : "npc_passive_luck_a");
                    enchantment.mData.mType = ESM::Enchantment::ConstantEffect;
                    enchantment.mEffects.populate({{ESM::MagicEffect::FortifyAttribute, {},
                        ESM::Attribute::Luck, ESM::RT_Self, 0, 0, i ? 11 : 7, i ? 11 : 7}});
                    if (generalConstants)
                        enchantment.mEffects.populate({
                            {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Luck, ESM::RT_Self, 0, 0, i ? 11 : 7, i ? 11 : 7},
                            {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 0, 0, 0, 15},
                            {ESM::MagicEffect::FortifySkill, ESM::Skill::Axe, {}, ESM::RT_Self, 0, 0, 4, 9},
                            {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 0, 0, 1, 3},
                            {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Intelligence, ESM::RT_Self, 0, 0, 9, 9}});
                    auto& shirt = passiveShirts[size_t(i)];
                    shirt = *base.store().get<ESM::Clothing>().find(ESM::RefId::stringRefId("common_shirt_01"));
                    shirt.mId = ESM::RefId::stringRefId(i ? "npc_passive_shirt_b" : "npc_passive_shirt_a");
                    shirt.mEnchant = enchantment.mId;
                    shirt.mScript = {};
                    shirt.mData.mValue = i ? 50 : 100;
                }
                npc.mInventory.mList = {{1, passiveShirts[0].mId}, {1, passiveShirts[1].mId}};
                if (generalConstants)
                {
                    const auto& settings = base.store().get<ESM::GameSetting>();
                    passiveMagickaMultiplier = settings.find("fNPCbaseMagickaMult")->mValue.getFloat();
                    passiveSettings.damageStrengthBase = settings.find("fDamageStrengthBase")->mValue.getFloat();
                    passiveSettings.damageStrengthMultiplier = settings.find("fDamageStrengthMult")->mValue.getFloat();
                    passiveSettings.unarmoredBase1 = settings.find("fUnarmoredBase1")->mValue.getFloat();
                    passiveSettings.unarmoredBase2 = settings.find("fUnarmoredBase2")->mValue.getFloat();
                    passiveSettings.combatArmorMinimumMultiplier = settings.find("fCombatArmorMinMult")->mValue.getFloat();
                    defenseWeapon = *base.store().get<ESM::Weapon>().find(ESM::RefId::stringRefId("iron shortsword"));
                    auto& enchantment = passiveEnchantments[2]; enchantment.blank();
                    enchantment.mId = ESM::RefId::stringRefId("npc_passive_ring_enchantment");
                    enchantment.mData.mType = ESM::Enchantment::ConstantEffect;
                    enchantment.mEffects.populate({
                        {ESM::MagicEffect::ResistFire, {}, {}, ESM::RT_Self, 0, 0, 1, 13},
                        {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Agility, ESM::RT_Self, 0, 0, 0, 0}});
                    auto& ring = passiveShirts[2]; ring = passiveShirts[0];
                    ring.mId = ESM::RefId::stringRefId("npc_passive_ring");
                    ring.mData.mType = ESM::Clothing::Ring; ring.mParts.mParts.clear();
                    ring.mEnchant = enchantment.mId;
                    npc.mInventory.mList.push_back({1, ring.mId});
                    auto& unsupported = passiveEnchantments[3]; unsupported = passiveEnchantments[0];
                    unsupported.mId = ESM::RefId::stringRefId("npc_passive_unsupported");
                    unsupported.mEffects.mList.back().mData.mEffectID = ESM::MagicEffect::RestoreHealth;
                    unsupported.mEffects.mList.back().mData.mAttribute = {};
                    auto& invalidShirt = passiveShirts[3]; invalidShirt = passiveShirts[0];
                    invalidShirt.mId = ESM::RefId::stringRefId("npc_passive_invalid_shirt");
                    invalidShirt.mData.mValue = 1; invalidShirt.mEnchant = unsupported.mId;
                    npc.mInventory.mList.push_back({1, invalidShirt.mId});
                }
            }
            ESM::Enchantment strikeEnchantment;
            ESM::Weapon strikeWeapon;
            ESM::Enchantment projectileEnchantment;
            ESM::Weapon projectileWeapon;
            std::vector<ESM::Armor> defenseArmor;
            if (defense)
            {
                defenseWeapon = *base.store().get<ESM::Weapon>().find(ESM::RefId::stringRefId("iron shortsword"));
                defenseStrengthBase = base.store().get<ESM::GameSetting>()
                    .find("fDamageStrengthBase")->mValue.getFloat();
                defenseStrengthMultiplier = base.store().get<ESM::GameSetting>()
                    .find("fDamageStrengthMult")->mValue.getFloat();
                const std::array types{ESM::Armor::Helmet, ESM::Armor::Cuirass, ESM::Armor::Greaves,
                    ESM::Armor::LPauldron, ESM::Armor::RPauldron, ESM::Armor::LGauntlet,
                    ESM::Armor::RGauntlet, ESM::Armor::Boots, ESM::Armor::Shield};
                for (size_t index = 0; index < types.size() - size_t(!shield); ++index)
                {
                    ESM::Armor armor; armor.blank();
                    armor.mId = ESM::RefId::stringRefId("npc_defense_" + std::to_string(index));
                    armor.mData.mType = types[index]; armor.mData.mWeight = 5;
                    armor.mData.mArmor = 60; armor.mData.mHealth = 100;
                    if (types[index] == ESM::Armor::Boots)
                        armor.mParts.mParts.push_back({ESM::PRT_LFoot, {}, {}});
                    npc.mInventory.mList.push_back({1, armor.mId});
                    defenseArmor.push_back(armor);
                }
            }
            if (strike)
            {
                strikeEnchantment.blank();
                strikeEnchantment.mId = ESM::RefId::stringRefId("npc_strike_enchantment");
                strikeEnchantment.mData.mType = ESM::Enchantment::WhenStrikes;
                strikeEnchantment.mData.mCost = 2;
                strikeEnchantment.mData.mCharge = 20;
                strikeEnchantment.mEffects.populate({
                    {ESM::MagicEffect::RestoreFatigue, {}, {}, ESM::RT_Self, 0, 0, 5, 5},
                    {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Target, 0, 0, 5, 5}});
                if (effectLifecycle)
                    strikeEnchantment.mEffects.populate({
                        {ESM::MagicEffect::RestoreFatigue, {}, {}, ESM::RT_Self, 0, 0, 5, 5},
                        {ESM::MagicEffect::ResistNormalWeapons, {}, {}, ESM::RT_Self, 0, 2, 60, 60},
                        {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Target, 0, 0, 5, 5}});
                if (durableCasters)
                    strikeEnchantment.mEffects.populate({
                        {ESM::MagicEffect::FireDamage, {}, {}, ESM::RT_Self, 0, 2, 1000, 1000},
                        {ESM::MagicEffect::ResistNormalWeapons, {}, {}, ESM::RT_Target, 0, 20, 60, 60}});
                strikeWeapon = *base.store().get<ESM::Weapon>().find(
                    ESM::RefId::stringRefId("iron shortsword"));
                strikeWeapon.mId = ESM::RefId::stringRefId("npc_strike_sword");
                strikeWeapon.mEnchant = strikeEnchantment.mId;
            }
            if (combat)
            {
                if (sourceWaits) npc.mNpdt.mHealth = 20;
                npc.mNpdtType = ESM::NPC::NPC_DEFAULT;
                npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::ShortBlade)] = 100;
                npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::HandToHand)] = 50;
                if (shield) npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::Block)] = 100;
                if (weaponCompetition) npc.mInventory.mList.push_back({1, ESM::RefId::stringRefId("iron shortsword")});
                if (!automaticCasts) npc.mInventory.mList.push_back({1, strike ? strikeWeapon.mId
                    : ESM::RefId::stringRefId("iron shortsword")});
            }
            ESM::Spell restore;
            ESM::Spell ordinaryRestore;
            ESM::Spell mixedRestore;
            ESM::Spell targetRestore;
            ESM::Spell ordinaryTarget;
            ESM::Spell targetDamage;
            ESM::Spell timedResistance;
            ESM::Spell targetResistance;
            ESM::Spell normalResistance;
            ESM::Spell elementalDamage;
            ESM::Spell timedRestore;
            ESM::Spell slowRestore;
            ESM::Spell wardBeforeDamage;
            ESM::Spell damageBeforeWard;
            ESM::Enchantment rangedEnchantment;
            ESM::Enchantment usedEnchantment;
            ESM::Clothing usedItem;
            ESM::Enchantment usedWardEnchantment;
            ESM::Clothing usedWardItem;
            ESM::Enchantment onceEnchantment;
            ESM::Clothing onceItem;
            if (spell)
            {
                restore.blank();
                restore.mId = ESM::RefId::stringRefId("npc_instant_restore");
                restore.mData.mType = ESM::Spell::ST_Spell;
                restore.mData.mFlags = ESM::Spell::F_Always;
                restore.mData.mCost = 1;
                restore.mEffects.populate({{ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 0, 20, 20}});
                npc.mSpells.mList.push_back(restore.mId);
                ordinaryRestore = restore;
                ordinaryRestore.mId = ESM::RefId::stringRefId("npc_ordinary_restore");
                ordinaryRestore.mData.mFlags = 0;
                npc.mSpells.mList.push_back(ordinaryRestore.mId);
                mixedRestore.blank();
                mixedRestore.mId = ESM::RefId::stringRefId("npc_mixed_restore");
                mixedRestore.mData.mType = ESM::Spell::ST_Spell;
                mixedRestore.mData.mFlags = ESM::Spell::F_Always;
                mixedRestore.mData.mCost = 1;
                mixedRestore.mEffects.populate({
                    {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 0, 20, 20},
                    {ESM::MagicEffect::RestoreMagicka, {}, {}, ESM::RT_Self, 0, 0, 1, 1}});
                npc.mSpells.mList.push_back(mixedRestore.mId);
                targetRestore.blank();
                targetRestore.mId = ESM::RefId::stringRefId("npc_target_restore");
                targetRestore.mData.mType = ESM::Spell::ST_Spell;
                targetRestore.mData.mFlags = ESM::Spell::F_Always;
                targetRestore.mData.mCost = 1;
                targetRestore.mEffects.populate({
                    {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Target, 0, 0, 7, 7}});
                npc.mSpells.mList.push_back(targetRestore.mId);
                ordinaryTarget = targetRestore;
                ordinaryTarget.mId = ESM::RefId::stringRefId("npc_ordinary_target");
                ordinaryTarget.mData.mFlags = 0;
                npc.mSpells.mList.push_back(ordinaryTarget.mId);
                if (timed)
                {
                    timedResistance.blank();
                    timedResistance.mId = ESM::RefId::stringRefId("npc_timed_resistance");
                    timedResistance.mData.mType = ESM::Spell::ST_Spell;
                    timedResistance.mData.mFlags = ESM::Spell::F_Always;
                    timedResistance.mData.mCost = 1;
                    timedResistance.mEffects.populate({
                        {ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Self, 0, 1, 100, 100}});
                    npc.mSpells.mList.push_back(timedResistance.mId);
                    targetResistance = timedResistance;
                    targetResistance.mId = ESM::RefId::stringRefId("npc_target_resistance");
                    targetResistance.mEffects.populate({
                        {ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Target, 0, 1, 100, 100}});
                    npc.mSpells.mList.push_back(targetResistance.mId);
                    if (effectLifecycle)
                    {
                        normalResistance = timedResistance;
                        normalResistance.mId = ESM::RefId::stringRefId("npc_normal_resistance");
                        normalResistance.mEffects.populate({
                            {ESM::MagicEffect::ResistNormalWeapons, {}, {}, ESM::RT_Self, 0, 2, 60, 60}});
                        npc.mSpells.mList.push_back(normalResistance.mId);
                        elementalDamage = targetResistance;
                        elementalDamage.mId = ESM::RefId::stringRefId("npc_elemental_damage");
                        elementalDamage.mEffects.populate({
                            {ESM::MagicEffect::FireDamage, {}, {}, ESM::RT_Target, 0, 2, 6, 6}});
                        npc.mSpells.mList.push_back(elementalDamage.mId);
                        timedRestore = timedResistance;
                        timedRestore.mId = ESM::RefId::stringRefId("npc_timed_restore");
                        timedRestore.mEffects.populate({
                            {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 2, 6, 6}});
                        npc.mSpells.mList.push_back(timedRestore.mId);
                        slowRestore = timedRestore;
                        slowRestore.mId = ESM::RefId::stringRefId("npc_slow_restore");
                        slowRestore.mEffects.populate({
                            {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 20, 1, 1}});
                        npc.mSpells.mList.push_back(slowRestore.mId);
                        wardBeforeDamage = timedResistance;
                        wardBeforeDamage.mId = ESM::RefId::stringRefId("npc_ward_before_damage");
                        wardBeforeDamage.mEffects.populate({
                            {ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Self, 0, 2, 100, 100},
                            {ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Self, 0, 0, 8, 8}});
                        npc.mSpells.mList.push_back(wardBeforeDamage.mId);
                        damageBeforeWard = wardBeforeDamage;
                        damageBeforeWard.mId = ESM::RefId::stringRefId("npc_damage_before_ward");
                        damageBeforeWard.mEffects.populate({
                            {ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Self, 0, 0, 8, 8},
                            {ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Self, 0, 2, 100, 100}});
                        if (actorCasts)
                            damageBeforeWard.mEffects.mList.front().mData.mMagnMin
                                = damageBeforeWard.mEffects.mList.front().mData.mMagnMax = 1000;
                        npc.mSpells.mList.push_back(damageBeforeWard.mId);
                    }
                }
                if (projectile)
                {
                    targetDamage.blank();
                    targetDamage.mId = ESM::RefId::stringRefId("npc_target_damage");
                    targetDamage.mData.mType = ESM::Spell::ST_Spell;
                    targetDamage.mData.mFlags = ESM::Spell::F_Always;
                    targetDamage.mData.mCost = 1;
                    if (area)
                        targetDamage.mEffects.populate({
                            {ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Target, 8, 0, 10, 10}});
                    else
                        targetDamage.mEffects.populate({
                            {ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Target, 0, 0, 10, 10},
                            {ESM::MagicEffect::DamageMagicka, {}, {}, ESM::RT_Target, 0, 0, 3, 8},
                            {ESM::MagicEffect::DamageFatigue, {}, {}, ESM::RT_Target, 0, 0, 4, 9}});
                    npc.mSpells.mList.push_back(targetDamage.mId);
                    usedEnchantment.blank();
                    usedEnchantment.mId = ESM::RefId::stringRefId("npc_used_damage");
                    usedEnchantment.mData.mType = ESM::Enchantment::WhenUsed;
                    usedEnchantment.mData.mCost = 2;
                    usedEnchantment.mData.mCharge = 20;
                    usedEnchantment.mEffects.populate({
                        {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Self, 0, 0, 5, 5},
                        {ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Target,
                            area && !playerTarget ? 8 : 0, 0, 10, 10}});
                    usedItem = *base.store().get<ESM::Clothing>().find(
                        ESM::RefId::stringRefId("common_shirt_01"));
                    usedItem.mId = ESM::RefId::stringRefId("npc_used_shirt");
                    usedItem.mEnchant = usedEnchantment.mId;
                    usedItem.mScript = {};
                    npc.mInventory.mList.push_back({1, usedItem.mId});
                    if (effectLifecycle)
                    {
                        usedWardEnchantment = usedEnchantment;
                        usedWardEnchantment.mId = ESM::RefId::stringRefId("npc_used_ward");
                        usedWardEnchantment.mEffects.populate({
                            {ESM::MagicEffect::ResistNormalWeapons, {}, {}, ESM::RT_Self, 0, 2, 60, 60}});
                        usedWardItem = usedItem;
                        usedWardItem.mId = ESM::RefId::stringRefId("npc_used_ward_shirt");
                        usedWardItem.mEnchant = usedWardEnchantment.mId;
                        npc.mInventory.mList.push_back({1, usedWardItem.mId});
                    }
                    if (collection)
                    {
                        onceEnchantment = usedEnchantment;
                        onceEnchantment.mId = ESM::RefId::stringRefId("npc_once_damage");
                        onceEnchantment.mData.mType = ESM::Enchantment::CastOnce;
                        onceItem = usedItem;
                        onceItem.mId = ESM::RefId::stringRefId("npc_once_shirt");
                        onceItem.mEnchant = onceEnchantment.mId;
                        npc.mInventory.mList.push_back({2, onceItem.mId});
                    }
                }
                rangedEnchantment.blank();
                rangedEnchantment.mId = ESM::RefId::stringRefId("npc_ranged_enchantment");
                rangedEnchantment.mData.mType = ESM::Enchantment::WhenUsed;
                rangedEnchantment.mData.mCost = 1;
                rangedEnchantment.mData.mCharge = 20;
                rangedEnchantment.mEffects.populate({
                    {ESM::MagicEffect::RestoreFatigue, {}, {}, ESM::RT_Self, 0, 0, 5, 5},
                    {ESM::MagicEffect::RestoreHealth, {}, {}, ESM::RT_Target, 0, 0, 7, 7}});
            }
            if (automaticCasts)
            {
                // A higher-rated but currently unexecutable Touch source must
                // not hide the Target spell that the shared launch can execute.
                targetDamage.mEffects.populate({
                    {ESM::MagicEffect::FireDamage, {}, {}, ESM::RT_Touch, 0, 2, 100, 100}});
                npc.mSpells.mList = {targetDamage.mId, elementalDamage.mId};
            }
            if (fullSelection)
            {
                npc.mNpdt.mHealth = 400;
                usedItem.mData.mType = ESM::Clothing::Ring;
                usedItem.mData.mValue = 1000;
                usedEnchantment.mEffects = elementalDamage.mEffects;
                usedEnchantment.mData.mCharge = 2;
                if (castLifecycle)
                {
                    usedEnchantment.mEffects.mList.push_back({{ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength,
                        ESM::RT_Self, 32, 2, 4, 8}, 1});
                    usedEnchantment.mEffects.mList.push_back({{ESM::MagicEffect::FortifySkill, ESM::Skill::Destruction, {},
                        ESM::RT_Target, 0, 2, 3, 7}, 2});
                    usedEnchantment.mEffects.mList.push_back({{ESM::MagicEffect::RestoreFatigue, {}, {},
                        ESM::RT_Touch, 0, 1, 3, 3}, 3});
                }
                std::erase_if(npc.mInventory.mList, [&](const auto& item) { return item.mItem == usedWardItem.mId; });
            }
            if (npcRanged)
            {
                const int type = encounterProfile.ends_with("crossbow") ? ESM::Weapon::MarksmanCrossbow
                    : encounterProfile.ends_with("thrown") ? ESM::Weapon::MarksmanThrown : ESM::Weapon::MarksmanBow;
                require(encounterProfile == "npc-bow" || encounterProfile == "npc-crossbow"
                    || encounterProfile == "npc-thrown" || encounterProfile == "npc-enchanted-bow"
                    || encounterProfile == "npc-enchanted-crossbow"
                    || encounterProfile == "npc-enchanted-thrown" || recoverableProjectile, "Unknown NPC ranged loadout");
                const auto plain = [&](int wanted) {
                    if (wanted == ESM::Weapon::MarksmanThrown)
                    {
                        const auto* stock = base.store().get<ESM::Weapon>().find(
                            ESM::RefId::stringRefId("steel throwing star"));
                        require(stock->mData.mType == wanted && stock->mScript.empty()
                            && stock->mEnchant.empty(), "Stock throwing star is not a plain ranged source");
                        return stock->mId;
                    }
                    const ESM::Weapon* selected = nullptr;
                    for (const auto& record : base.store().get<ESM::Weapon>())
                        if (record.mData.mType == wanted && record.mScript.empty() && record.mEnchant.empty()
                            && (!selected || record.mId < selected->mId)) selected = &record;
                    require(selected, "Real loadout lacks a plain ranged source");
                    return selected->mId;
                };
                auto weapon = plain(type);
                auto ammunition = type == ESM::Weapon::MarksmanThrown ? weapon
                    : plain(MWMechanics::getWeaponType(type)->mAmmoType);
                if (enchantedProjectile)
                {
                    projectileEnchantment.blank();
                    projectileEnchantment.mId = ESM::RefId::stringRefId("ranged_impact_enchantment");
                    projectileEnchantment.mData.mType = !recoverableProjectile ? ESM::Enchantment::WhenStrikes
                        : encounterProfile.find("once") != std::string_view::npos ? ESM::Enchantment::CastOnce
                        : encounterProfile.find("constant") != std::string_view::npos ? ESM::Enchantment::ConstantEffect
                        : ESM::Enchantment::WhenUsed;
                    projectileEnchantment.mData.mCost = 2;
                    projectileEnchantment.mData.mCharge = 20;
                    projectileEnchantment.mEffects.populate({
                        {ESM::MagicEffect::ResistFire, {}, {}, ESM::RT_Self, 0, 20, 4, 4},
                        {ESM::MagicEffect::ResistFrost, {}, {}, ESM::RT_Touch, 10, 20, 5, 5},
                        {ESM::MagicEffect::ResistShock, {}, {}, ESM::RT_Target, 0, 20, 6, 6}});
                    if (projectileEnchantment.mData.mType == ESM::Enchantment::ConstantEffect)
                        projectileEnchantment.mEffects.populate({
                            {ESM::MagicEffect::ResistFire, {}, {}, ESM::RT_Self, 0, 0, 4, 4}});
                    projectileWeapon = *base.store().get<ESM::Weapon>().find(ammunition);
                    projectileWeapon.mId = ESM::RefId::stringRefId("ranged_impact_projectile");
                    projectileWeapon.mEnchant = projectileEnchantment.mId;
                    ammunition = projectileWeapon.mId;
                    if (type == ESM::Weapon::MarksmanThrown) weapon = ammunition;
                }
                npc.mSpells.mList.clear();
                npc.mInventory.mList = {{type == ESM::Weapon::MarksmanThrown ? 40 : 1, weapon}};
                if (type != ESM::Weapon::MarksmanThrown) npc.mInventory.mList.push_back({40, ammunition});
                npc.mNpdt.mHealth = 35;
                npc.mNpdt.mMana = npc.mNpdt.mFatigue = 1000;
                npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::Marksman)] = 255;
                npc.mAiData.mFight = 100; npc.mAiData.mFlee = 0;
                std::cout << "npc-ranged profile=" << encounterProfile << " weapon=" << weapon
                    << " ammunition=" << ammunition << '\n';
            }
            const bool creatureEncounter = encounterProfile == "vanilla-knockdown-dremora"
                || effectFamily == "ai-creature";
            const bool customBody = encounterProfile.starts_with("vanilla-knockdown-custom:");
            const bool physicalKnockdown = encounterProfile.starts_with("vanilla-knockdown-");
            if (encounterProfile == "vanilla-melee" || physicalKnockdown)
            {
                const auto weapon = ESM::RefId::stringRefId("iron longsword");
                require(base.store().get<ESM::Weapon>().search(weapon), "Encounter weapon missing");
                npc.mSpells.mList.clear();
                npc.mInventory.mList = {{1, weapon}, {1, ESM::RefId::stringRefId("common_shirt_01")}};
                npc.mNpdt.mHealth = 10000; npc.mNpdt.mMana = 10000; npc.mNpdt.mFatigue = 10000;
                for (auto& skill : npc.mNpdt.mSkills) skill = 100;
                if (physicalKnockdown)
                {
                    const auto body = (creatureEncounter || customBody) ? std::string_view("male") : encounterProfile.substr(std::string_view("vanilla-knockdown-").size());
                    require(body == "male" || body == "female" || body == "khajiit" || body == "argonian",
                        "Unknown knockdown body profile");
                    const auto race = ESM::RefId::stringRefId(body == "khajiit" ? "khajiit"
                        : body == "argonian" ? "argonian" : "dark elf");
                    const ESM::NPC* appearance = nullptr;
                    for (const auto& candidate : base.store().get<ESM::NPC>())
                        if (candidate.mRace == race && candidate.isMale() == (body != "female")
                            && !candidate.mHead.empty() && (!appearance || candidate.mId < appearance->mId))
                            appearance = &candidate;
                    require(appearance, "Knockdown body appearance missing");
                    npc.mRace = appearance->mRace; npc.mHead = appearance->mHead; npc.mHair = appearance->mHair;
                    npc.mFlags = (npc.mFlags & ~ESM::NPC::Female) | (appearance->mFlags & ESM::NPC::Female);
                    // Lower the stock threshold without replacing hit/knockdown rolls,
                    // weapon records or authored animation durations.
                    npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Agility)] = 0;
                }
                std::ofstream(scratch / "encounter.txt") << "profile " << encounterProfile
                    << "\nweapon iron longsword\nmelee-speed "
                    << (creatureEncounter ? 1.f : base.store().get<ESM::Weapon>().find(weapon)->mData.mSpeed) << '\n';
            }
            else if (!encounterProfile.empty() && !npcRanged
                && !(encounterProfile.ends_with("-release") || encounterProfile.ends_with("-flight")))
            {
                const bool tr = encounterProfile.starts_with("tr-");
                const bool itemProfile = encounterProfile.ends_with("item");
                require(encounterProfile == "vanilla-spell" || encounterProfile == "vanilla-multi-spell"
                    || encounterProfile == "vanilla-multi-loop" || encounterProfile == "tr-spell"
                    || encounterProfile == "vanilla-item" || encounterProfile == "tr-item", "Unknown encounter profile");
                auto eligible = [&](const ESM::EffectList& effects) {
                    const auto plan = prepareInstantEffects(effects, base.store(), true);
                    return plan && plan->hasRange(ESM::RT_Target)
                        && std::ranges::any_of(plan->effects, [](const auto& effect) {
                            return effect.mRange == ESM::RT_Target && (effect.mEffectID == ESM::MagicEffect::FireDamage
                                || effect.mEffectID == ESM::MagicEffect::FrostDamage
                                || effect.mEffectID == ESM::MagicEffect::ShockDamage
                                || effect.mEffectID == ESM::MagicEffect::Poison);
                        }) && std::ranges::all_of(plan->effects, [](const auto& effect) {
                            return effect.mMagnMax <= 40 && effect.mDuration <= 30;
                        });
                };
                auto origin = [&](const ESM::RefId& id) {
                    return id.is<ESM::StringRefId>() && id.getRefIdString().starts_with("T_") == tr;
                };
                std::vector<const ESM::Spell*> spells;
                for (const auto& source : base.store().get<ESM::Spell>())
                    if (origin(source.mId) && source.mData.mType == ESM::Spell::ST_Spell
                        && eligible(source.mEffects) && MWMechanics::calcSpellCost(source, base.store()) <= 40)
                    {
                        const auto targets = std::ranges::count_if(source.mEffects.mList,
                            [](const auto& effect) { return effect.mData.mRange == ESM::RT_Target; });
                        if (!encounterProfile.starts_with("vanilla-multi-") || targets >= 2)
                            spells.push_back(&source);
                    }
                std::ranges::sort(spells, {}, [](const auto* source) { return source->mId.getRefIdString(); });
                require(!spells.empty(), "Real loadout has no eligible encounter spell");
                // Copy only the actor/placement fixture. Spell, enchantment and item
                // records remain unchanged in the selected external loadout.
                npc.mSpells.mList = {spells.front()->mId};
                npc.mInventory.mList = {{1, ESM::RefId::stringRefId("common_shirt_01")}};
                npc.mNpdt.mHealth = 10000; npc.mNpdt.mMana = 10000; npc.mNpdt.mFatigue = 1000;
                for (auto& skill : npc.mNpdt.mSkills) skill = 100;
                std::ofstream metadata(scratch / "encounter.txt");
                metadata << "profile " << encounterProfile << "\nspell " << spells.front()->mId.getRefIdString() << '\n';
                if (encounterProfile.starts_with("vanilla-multi-"))
                {
                    osg::Vec4 color(0.f, 0.f, 0.f, 0.f);
                    size_t count = 0;
                    size_t continuous = 0;
                    int duration = 0;
                    for (const auto& entry : spells.front()->mEffects.mList)
                        if (entry.mData.mRange == ESM::RT_Target)
                        {
                            const auto* visual = base.store().get<ESM::MagicEffect>().find(entry.mData.mEffectID);
                            color += visual->getColor();
                            continuous += (visual->mData.mFlags & ESM::MagicEffect::ContinuousVfx) != 0;
                            duration = std::max(duration, entry.mData.mDuration);
                            ++count;
                        }
                    color /= float(count);
                    if (encounterProfile == "vanilla-multi-loop") duration = 12;
                    metadata << "target_effects " << count << "\nbolt_light "
                        << color[0] << ' ' << color[1] << ' ' << color[2] << ' ' << color[3]
                        << "\ncontinuous_effects " << continuous << "\nmaximum_duration " << duration << '\n';
                }
                if (itemProfile)
                {
                    std::vector<const ESM::Clothing*> items;
                    for (const auto& source : base.store().get<ESM::Clothing>())
                    {
                        const auto* enchantment = base.store().get<ESM::Enchantment>().search(source.mEnchant);
                        if (origin(source.mId) && source.mScript.empty() && enchantment
                            && enchantment->mData.mType == ESM::Enchantment::WhenUsed
                            && eligible(enchantment->mEffects)) items.push_back(&source);
                    }
                    std::ranges::sort(items, {}, [](const auto* source) { return source->mId.getRefIdString(); });
                    require(!items.empty(), "Real loadout has no eligible encounter WhenUsed item");
                    npc.mInventory.mList.push_back({1, items.front()->mId});
                    metadata << "item " << items.front()->mId.getRefIdString() << "\nenchantment "
                        << items.front()->mEnchant.getRefIdString() << '\n';
                }
            }
            std::array<ESM::Weapon, 2> executionWeapons;
            ESM::Enchantment executionEnchantment;
            if (weaponExecution)
            {
                executionEnchantment.blank();
                executionEnchantment.mId = ESM::RefId::stringRefId("npc_weapon_passive");
                executionEnchantment.mData.mType = ESM::Enchantment::ConstantEffect;
                executionEnchantment.mEffects.populate({{ESM::MagicEffect::FortifyAttribute, {},
                    ESM::Attribute::Luck, ESM::RT_Self, 0, 0, 1, 1}});
                if (encounterProfile.find("combined") != std::string_view::npos)
                    executionEnchantment.mEffects.populate({{ESM::MagicEffect::Shield, {}, {}, ESM::RT_Self, 0, 0, 5, 5}});
                npc.mSpells.mList.clear(); npc.mInventory.mList.clear();
                npc.mNpdt.mHealth = 10000; npc.mNpdt.mFatigue = 10000;
                for (auto& skill : npc.mNpdt.mSkills) skill = 100;
                for (size_t i = 0; i < executionWeapons.size(); ++i)
                {
                    auto& weapon = executionWeapons[i];
                    weapon = *base.store().get<ESM::Weapon>().find(ESM::RefId::stringRefId(i ? "iron spear" : "iron shortsword"));
                    weapon.mId = ESM::RefId::stringRefId(i ? "npc_repeat_spear" : "npc_break_sword");
                    weapon.mEnchant = {}; weapon.mScript = {};
                    if (!i) weapon.mEnchant = executionEnchantment.mId;
                    weapon.mData.mHealth = i ? 1000 : 1;
                    weapon.mData.mSpeed = i ? 1.25f : 1.f;
                    for (auto* range : {&weapon.mData.mChop, &weapon.mData.mSlash, &weapon.mData.mThrust})
                        (*range)[0] = (*range)[1] = i ? 5 : 20;
                    npc.mInventory.mList.push_back({1, weapon.mId});
                }
            }
            std::ofstream stream(scratch / "NpcDoors.esp", std::ios::binary);
            ESM::ESMWriter out; out.setVersion(); out.setFormatVersion(ESM::DefaultFormatVersion); out.setType(0);
            out.addMaster("Morrowind.esm", 0); out.save(stream);
            if (sharedScript)
            {
                ESM::Global global; global.blank(); global.mId = ESM::RefId::stringRefId("ambient_counter_83");
                global.mValue.setType(ESM::VT_Long); global.mValue.setInteger(0);
                out.startRecord(ESM::Global::sRecordId, 0); global.save(out); out.endRecord(ESM::Global::sRecordId);
                for (bool stall : {false, true})
                {
                    ESM::Script script; script.blank();
                    const std::string name = stall ? "ambient_stall_83" : "ambient_pulse_83";
                    script.mId = ESM::RefId::stringRefId(name);
                    script.mScriptText = "begin " + name + "\nlong calls\nset calls to calls + 1\n"
                        "set ambient_counter_83 to ambient_counter_83 + 1\nMessageBox \"The bell rings.\"\n"
                        + std::string(stall ? "while ( 1 )\nendwhile\n" : "") + "end " + name + "\n";
                    out.startRecord(ESM::Script::sRecordId, 0); script.save(out); out.endRecord(ESM::Script::sRecordId);
                }
                if (personalBanks)
                    for (const auto& [name, body] : std::vector<std::pair<std::string, std::string>>{
                        {"ledger_x73", "set calls to calls + 1\nset ledger_x73.token to token + 1\n"
                            "set relay_q19.calls to relay_q19.calls + 5\nset relay_q19.phase to relay_q19.phase + 0.25\n"
                            "if ( calls != 2 )\nStartScript relay_q19\nendif\n"
                            "set ambient_counter_83 to ambient_counter_83 + 1\nMessageBox \"Private ledger.\""},
                        {"relay_q19", "set calls to calls + 1\nset ledger_x73.token to ledger_x73.token + 2\n"
                            "set ambient_counter_83 to ambient_counter_83 + 10\nStopScript relay_q19\nMessageBox \"Private relay.\""}})
                    {
                        ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId(name);
                        script.mScriptText = "begin " + name + "\nshort token\nlong calls\nfloat phase\n"
                            + (lifeEvents ? "long deaths\n" : "")
                            + (healthReads ? "float health\nfloat ratio\n" : "")
                            + (npcBanks ? "long stage\nlong items\nfloat posx\nfloat posy\nfloat yaw\n" : "")
                            + (sourceWaits ? name == "ledger_x73"
                                ? "set calls to calls + 1\nset phase to phase + GetSecondsPassed\n"
                                  "set ambient_counter_83 to ambient_counter_83 + 1\nset relay_q19.calls to relay_q19.calls + 7\n"
                                  + std::string(lifeEvents ? "if OnDeath == 1\nset deaths to deaths + 1\nendif\n" : "")
                                : "set calls to calls + 1\nset token to npc_door_actor->GetDisabled\n"
                                  + std::string(lifeEvents ? "set deaths to npc_door_actor->OnDeath\n" : "")
                                : personalDialogue ? std::string{} : body)
                            + (healthReads ? name == "ledger_x73"
                                ? "set health to GetHealth\nset ratio to GetHealthGetRatio\n"
                                : "set health to npc_door_actor->GetHealth\nset ratio to npc_door_actor->GetHealthGetRatio\n" : "")
                            + (npcBanks ? name == "ledger_x73"
                                ? "if ( MenuMode == 1 )\nreturn\nendif\nif ( GetPCSleep == 1 )\nreturn\nendif\n"
                                  "if ( CellChanged == 1 )\nreturn\nendif\nset stage to GetJournalIndex \"journey_t37\"\n"
                                  "set items to ( player->GetItemCount \"common_shirt_01\" ) + ( GetItemCount \"common_shirt_01\" )\n"
                                  "set posx to GetPos x\nset posy to GetPos y\nset yaw to GetAngle z\n"
                                : "set stage to GetJournalIndex \"journey_t37\"\n"
                                  "set items to ( player->GetItemCount \"common_shirt_01\" ) + ( npc_door_actor->GetItemCount \"common_shirt_01\" )\n"
                                  "set posx to npc_door_actor->GetPos x\nset posy to npc_door_actor->GetPos y\nset yaw to npc_door_actor->GetAngle z\n" : "")
                            + "\nend " + name;
                        out.startRecord(ESM::Script::sRecordId, 0); script.save(out); out.endRecord(ESM::Script::sRecordId);
                    }
                if (personalDialogue)
                {
                    ESM::NPC speaker = npc; speaker.mId = ESM::RefId::stringRefId("speaker_r29");
                    speaker.mScript = ESM::RefId::stringRefId("ledger_x73");
                    out.startRecord(ESM::NPC::sRecordId, 0); speaker.save(out); out.endRecord(ESM::NPC::sRecordId);
                    for (const char* name : {"journey_t37", "passage_k61", "followup_p82", "refusal_x5"})
                    {
                        ESM::Dialogue dialogue; dialogue.mId = ESM::RefId::stringRefId(name); dialogue.mStringId = name;
                        dialogue.blank();
                        dialogue.mType = std::string_view(name) == "journey_t37" ? ESM::Dialogue::Journal : ESM::Dialogue::Topic;
                        out.startRecord("DIAL"); dialogue.save(out); out.endRecord("DIAL");
                        ESM::DialInfo info; info.blank(); info.mId = ESM::RefId::stringRefId(std::string(name) + "_info");
                        if (dialogue.mType == ESM::Dialogue::Journal)
                        { info.mData.mJournalIndex = 10; info.mResponse = dialogueJournal
                            ? "Journal for %PCName|%PCClass|%cell|%ambient_counter_83|%pccrimelevel." : "A milestone."; }
                        else
                        {
                            info.mActor = personalIntents ? ESM::RefId{} : speaker.mId;
                            info.mResultScript = "set calls to calls + 1\nset token to token + 1\n"
                                "set ambient_counter_83 to ambient_counter_83 + 1\n"
                                "set relay_q19.calls to relay_q19.calls + 3\nJournal journey_t37 10\nAddTopic followup_p82\n";
                            if (dialogueNpc) info.mResultScript += "ModDisposition 17\n";
                            if (std::string_view(name) == "refusal_x5"
                                || (personalIntents && std::string_view(name) == "followup_p82"))
                                info.mResultScript += "Goodbye\n";
                            if (personalIntents && std::string_view(name) == "passage_k61")
                            {
                                ESM::DialogueCondition select;
                                select.mFunction = ESM::DialogueCondition::Function_Journal;
                                select.mVariable = "journey_t37";
                                select.mComparison = ESM::DialogueCondition::Comp_Eq;
                                select.mValue = 0;
                                info.mSelects.push_back(select);
                                // Authoritative filtering must stage the authenticated
                                // character's current resource and modified stat banks.
                                select.mFunction = ESM::DialogueCondition::Function_PcHealth;
                                select.mVariable.clear();
                                select.mComparison = ESM::DialogueCondition::Comp_Gt;
                                info.mSelects.push_back(select);
                                select.mFunction = ESM::DialogueCondition::Function_PcIntelligence;
                                info.mSelects.push_back(select);
                                select.mFunction = ESM::DialogueCondition::Function_PcAlchemy;
                                info.mSelects.push_back(select);
                                info.mResponse = "A private passage for %PCName|%PCClass|%cell|%ambient_counter_83|%pccrimelevel.";
                                info.mResultScript += storyActivity
                                    ? (escortActivity
                                            ? std::string(npcBanks ? "player->AddItem \"common_shirt_01\" 2\n"
                                                                     "player->RemoveItem \"common_shirt_01\" 1\n"
                                                                     "AddItem \"common_shirt_01\" 3\n"
                                                                     "RemoveItem \"common_shirt_01\" 1\n"
                                                                   : "")
                                                + (storyWander ? "AiWander 300 0 0 0 0 0 0 0 0 0 0 0 1\n" : "AiEscort player 0 320 -32 1\n")
                                            : "AiTravel 320 -32 1\n")
                                    : storyRelocation
                                    ? "PositionCell 200 -32 1 5400 \"NPC Door Contact Test\"\nset ambient_counter_83 to npc_door_actor->GetPos x\n"
                                    : storyEncounter ? "Disable\nset ambient_counter_83 to GetDisabled\n" : "Choice \"Proceed\" 7\n";
                            }
                            if (sourceWaits && !npcBanks)
                            {
                                info.mSelects.clear();
                                info.mResponse = "The source is available.";
                                info.mResultScript = std::string_view(name) == "passage_k61"
                                    ? "AddTopic followup_p82"
                                    : "Journal journey_t37 10";
                            }
                        }
                        if (dialogueDisposition && std::string_view(name) == "passage_k61")
                        {
                            info.mData.mDisposition = 1;
                            info.mResponse = "High disposition. " + info.mResponse;
                            info.mNext = ESM::RefId::stringRefId("low_disposition");
                            out.startRecord("INFO"); info.save(out); out.endRecord("INFO");
                            info.mPrev = info.mId;
                            info.mId = ESM::RefId::stringRefId("low_disposition");
                            info.mData.mDisposition = 0;
                            info.mResponse.replace(0, 18, "Low disposition. ");
                            info.mNext = ESM::RefId::stringRefId("answer_7");
                        }
                        out.startRecord("INFO"); info.save(out); out.endRecord("INFO");
                        if (personalIntents && dialogue.mType == ESM::Dialogue::Journal)
                        {
                            info.mId = ESM::RefId::stringRefId("finished_20");
                            info.mData.mJournalIndex = 20;
                            info.mQuestStatus = ESM::DialInfo::QS_Finished;
                            info.mResponse = dialogueJournal ? "Finished for ^PCName." : "Completed.";
                            out.startRecord("INFO");
                            info.save(out);
                            out.endRecord("INFO");
                        }
                        if (!sourceWaits && personalIntents && std::string_view(name) == "passage_k61")
                        {
                            if (dialogueDisposition) info.mPrev = info.mId;
                            info.mId = ESM::RefId::stringRefId("answer_7");
                            info.mNext = {};
                            info.mSelects.resize(1);
                            info.mSelects.front().mFunction = ESM::DialogueCondition::Function_Choice;
                            info.mSelects.front().mVariable.clear();
                            info.mSelects.front().mValue = 7;
                            info.mResponse = "Passage complete for ^PCName.";
                            info.mResultScript = "set calls to calls + 1\nJournal journey_t37 20\n";
                            if (dialogueNpc) info.mResultScript += "ModDisposition -9\n";
                            out.startRecord("INFO");
                            info.save(out);
                            out.endRecord("INFO");
                        }
                    }
                    if (npcBanks)
                    {
                        auto barrel = *base.store().get<ESM::Container>().begin();
                        barrel.mId = ESM::RefId::stringRefId("acquisition_x73");
                        barrel.mScript = {};
                        barrel.mInventory.mList = {{1, ESM::RefId::stringRefId("ring_keley")},
                            {1, ESM::RefId::stringRefId("common_shirt_01")}};
                        out.startRecord(ESM::Container::sRecordId, 0); barrel.save(out); out.endRecord(ESM::Container::sRecordId);
                        for (const auto& [scriptId, scriptText] : std::vector<std::pair<const char*, const char*>>{
                            {"fargoth_helper", "begin fargoth_helper\nlong calls\nset calls to calls + 1\nend fargoth_helper\n"},
                            {"fargothScript", "begin fargothScript\nshort ring\nlong calls\nset calls to calls + 1\n"
                                "if ( GetJournalIndex \"MS_FargothRing\" >= 100 )\nset ring to 1\nendif\nend fargothScript\n"},
                            {"nucciusScript", "begin nucciusScript\nshort state\nlong calls\nset calls to calls + 1\n"
                                "if ( CellChanged == 0 )\nreturn\nendif\n"
                                "if ( GetJournalIndex \"MS_Nuccius\" >= 100 )\nDisable\nset state to 1\nendif\nend nucciusScript\n"},
                            {"TR_m0_TelvanniHortDeathSc", "begin TR_m0_TelvanniHortDeathSc\nshort stop\nset stop to 1\n"
                                "StopScript TR_m0_TelvanniHortDeathSc\nend TR_m0_TelvanniHortDeathSc\n"},
                            {"TR_m1_T_EldaleSc", "begin TR_m1_T_EldaleSc\nshort doOnce\nlong calls\nfloat timer\n"
                                "set calls to calls + 1\nset timer to timer + GetSecondsPassed\n"
                                "if ( OnDeath == 1 )\nset ambient_counter_83 to 1\nStartScript TR_m0_TelvanniHortDeathSc\nendif\n"
                                "if ( GetJournalIndex \"TR_M1_GS_MQ_4\" >= 10 )\nset doOnce to 2\nendif\nend TR_m1_T_EldaleSc\n"}})
                        {
                            ESM::Script s; s.blank(); s.mId = ESM::RefId::stringRefId(scriptId); s.mScriptText = scriptText;
                            out.startRecord(ESM::Script::sRecordId, 0); s.save(out); out.endRecord(ESM::Script::sRecordId);
                        }
                        for (const auto& [npcId, scriptId] : std::vector<std::pair<const char*, const char*>>{
                            {"fargoth", "fargothScript"},
                            {"vodunius nuccius", "nucciusScript"},
                            {"TR_m1_T_Eldale", "TR_m1_T_EldaleSc"}})
                        {
                            ESM::NPC questNpc = npc;
                            questNpc.mId = ESM::RefId::stringRefId(npcId);
                            questNpc.mScript = ESM::RefId::stringRefId(scriptId);
                            out.startRecord(ESM::NPC::sRecordId, 0); questNpc.save(out); out.endRecord(ESM::NPC::sRecordId);
                        }
                        for (const auto& [dialId, isJournal, actorId, resultScript] : std::vector<std::tuple<const char*, bool, const char*, const char*>>{
                            {"MS_FargothRing", true, "", ""},
                            {"fargoth_ring_topic", false, "fargoth", "Journal MS_FargothRing 100\nModDisposition 50\nplayer->RemoveItem \"ring_keley\" 1\nplayer->AddItem \"common_shirt_01\" 1\n"},
                            {"MS_Nuccius", true, "", ""},
                            {"nuccius_topic", false, "vodunius nuccius", "Journal MS_Nuccius 100\nplayer->AddItem \"common_shirt_01\" 1\n"},
                            {"TR_M1_GS_MQ_4", true, "", ""},
                            {"puzzling riddles", false, "TR_m1_T_Eldale", "Journal TR_M1_GS_MQ_4 10\nModDisposition 10\n"}})
                        {
                            ESM::Dialogue dial; dial.mId = ESM::RefId::stringRefId(dialId); dial.mStringId = dialId;
                            dial.blank(); dial.mType = isJournal ? ESM::Dialogue::Journal : ESM::Dialogue::Topic;
                            out.startRecord("DIAL"); dial.save(out); out.endRecord("DIAL");
                            ESM::DialInfo info; info.blank();
                            info.mId = ESM::RefId::stringRefId(std::string(dialId) + "_info");
                            if (isJournal)
                            {
                                info.mData.mJournalIndex = std::string_view(dialId) == "TR_M1_GS_MQ_4" ? 10 : 100;
                                info.mQuestStatus = ESM::DialInfo::QS_Finished;
                                info.mResponse = "Quest journal entry.";
                            }
                            else
                            {
                                info.mActor = ESM::RefId::stringRefId(actorId);
                                info.mResponse = "Quest topic response.";
                                info.mResultScript = resultScript;
                            }
                            out.startRecord("INFO"); info.save(out); out.endRecord("INFO");
                        }
                    }
                }
            }
            if (dialogueDisposition)
            {
                // Stock Morrowind's bounty multiplier is zero. A winning fixture
                // setting proves the shared calculation reads this campaign's GMST.
                ESM::GameSetting setting; setting.blank(); setting.mId = ESM::RefId::stringRefId("fDispCrimeMod");
                setting.mValue.setType(ESM::VT_Float); setting.mValue.setFloat(.1f);
                out.startRecord("GMST"); setting.save(out); out.endRecord("GMST");
            }
            if (encounterProfile == "vanilla-multi-loop")
            {
                auto loop = *base.store().get<ESM::Spell>().find(npc.mSpells.mList.front());
                loop.mData.mFlags |= ESM::Spell::F_Always;
                loop.mData.mCost = 1;
                for (auto& effect : loop.mEffects.mList)
                    if (effect.mData.mRange == ESM::RT_Target)
                        effect.mData.mDuration = 12;
                out.startRecord(ESM::Spell::sRecordId, 0); loop.save(out); out.endRecord(ESM::Spell::sRecordId);
            }
            if (socialLifecycle)
            {
                ESM::Clothing robe; robe.blank();
                robe.mId = ESM::RefId::stringRefId("werewolfrobe");
                robe.mData.mType = ESM::Clothing::Robe;
                out.startRecord(ESM::Clothing::sRecordId, 0); robe.save(out);
                out.endRecord(ESM::Clothing::sRecordId);
            }
            if (aiDisposition || effectFamily == "ai-creature")
            {
                for (const auto [name, value] : {std::pair{"fAIFleeHealthMult", 200.f},
                        {"fAIFleeFleeMult", 1.f}, {"fFightDistanceMultiplier", .05f},
                        {"fFightDispMult", aiDisposition ? 3.f : 1.f}})
                {
                    auto setting = *base.store().get<ESM::GameSetting>().find(name);
                    setting.mValue.setFloat(value);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); setting.save(out);
                    out.endRecord(ESM::GameSetting::sRecordId);
                }
                auto distance = *base.store().get<ESM::GameSetting>().find("iFightDistanceBase");
                distance.mValue.setInteger(30);
                out.startRecord(ESM::GameSetting::sRecordId, 0); distance.save(out);
                out.endRecord(ESM::GameSetting::sRecordId);
                ESM::GameSetting fleeDistance; fleeDistance.mId = ESM::RefId::stringRefId("fFleeDistance");
                fleeDistance.mValue = ESM::Variant(3000.f);
                out.startRecord(ESM::GameSetting::sRecordId, 0); fleeDistance.save(out);
                out.endRecord(ESM::GameSetting::sRecordId);
                if (aiDisposition)
                {
                    auto crime = *base.store().get<ESM::GameSetting>().find("iCrimeAttack");
                    crime.mValue.setInteger(123);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); crime.save(out);
                    out.endRecord(ESM::GameSetting::sRecordId);
                    for (const auto [name, value] : {std::pair{"fDispCrimeMod", 1.f},
                            {"fDispWeaponDrawn", -100.f}, {"fDispFactionRankMult", 0.f},
                            {"fDispFactionRankBase", 1.f}, {"fDispFactionMod", 1.f}})
                    {
                        auto setting = *base.store().get<ESM::GameSetting>().find(name);
                        setting.mValue.setFloat(value);
                        out.startRecord(ESM::GameSetting::sRecordId, 0); setting.save(out);
                        out.endRecord(ESM::GameSetting::sRecordId);
                    }
                    ESM::GameSetting werewolf;
                    werewolf.mId = ESM::RefId::stringRefId("iWerewolfFightMod");
                    werewolf.mValue.setType(ESM::VT_Int);
                    werewolf.mValue.setInteger(100);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); werewolf.save(out);
                    out.endRecord(ESM::GameSetting::sRecordId);
                    if (socialLifecycle)
                    {
                        for (const auto name : {"iFightAttack", "iFightAttacking"})
                        {
                            ESM::GameSetting fight;
                            fight.mId = ESM::RefId::stringRefId(name);
                            fight.mValue.setType(ESM::VT_Int);
                            fight.mValue.setInteger(1000);
                            out.startRecord(ESM::GameSetting::sRecordId, 0); fight.save(out);
                            out.endRecord(ESM::GameSetting::sRecordId);
                        }
                        ESM::GameSetting health;
                        health.mId = ESM::RefId::stringRefId("fWereWolfHealth");
                        health.mValue = ESM::Variant(2.f);
                        out.startRecord(ESM::GameSetting::sRecordId, 0); health.save(out);
                        out.endRecord(ESM::GameSetting::sRecordId);
                        ESM::GameSetting bounty;
                        bounty.mId = ESM::RefId::stringRefId("iWereWolfBounty");
                        bounty.mValue.setType(ESM::VT_Int);
                        bounty.mValue.setInteger(1000);
                        out.startRecord(ESM::GameSetting::sRecordId, 0); bounty.save(out);
                        out.endRecord(ESM::GameSetting::sRecordId);
                    }
                    ESM::Faction faction; faction.blank();
                    faction.mId = ESM::RefId::stringRefId("ai_test_faction");
                    faction.mRanks[0] = "Associate";
                    faction.mRanks[1] = "Member";
                    faction.mReactions[faction.mId] = -100;
                    out.startRecord(ESM::Faction::sRecordId, 0); faction.save(out, false);
                    out.endRecord(ESM::Faction::sRecordId);
                    for (const auto [id, body] : {
                             std::pair{"ai_faction_script", "PCJoinFaction \"ai_test_faction\"\nPCRaiseRank \"ai_test_faction\"\n"},
                             {"ai_faction_expel", "PcExpell \"ai_test_faction\"\n"},
                             {"ai_faction_loop", "while ( 1 == 1 )\nendwhile\n"},
                             {"ai_faction_unsupported", "ModHealth 10\n"}})
                    {
                        ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId(id);
                        script.mScriptText = "Begin " + std::string(id) + "\n" + body + "End " + id + "\n";
                        out.startRecord(ESM::Script::sRecordId, 0); script.save(out);
                        out.endRecord(ESM::Script::sRecordId);
                    }
                }
            }
            if (npcRanged)
            {
                auto recovery = *base.store().get<ESM::GameSetting>().find("fProjectileThrownStoreChance");
                recovery.mValue.setFloat(100.f);
                out.startRecord(ESM::GameSetting::sRecordId, 0); recovery.save(out);
                out.endRecord(ESM::GameSetting::sRecordId);
                if (enchantedProjectile)
                {
                    out.startRecord(ESM::Enchantment::sRecordId, 0);
                    projectileEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    out.startRecord(ESM::Weapon::sRecordId, 0);
                    projectileWeapon.save(out); out.endRecord(ESM::Weapon::sRecordId);
                }
            }
            if (weaponExecution)
            {
                out.startRecord(ESM::Enchantment::sRecordId, 0);
                executionEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
            }
            if (weaponExecution) for (const auto& weapon : executionWeapons)
            {
                out.startRecord(ESM::Weapon::sRecordId, 0); weapon.save(out); out.endRecord(ESM::Weapon::sRecordId);
            }
            if (encounterProfile.find("combined") != std::string_view::npos)
            {
                npc.mNpdt.mHealth = 1000;
                const ESM::Armor* selected = nullptr;
                for (bool preferTr : {true, false})
                {
                    for (const auto& armor : base.store().get<ESM::Armor>())
                        if (armor.mData.mType == ESM::Armor::Cuirass && armor.mScript.empty()
                            && armor.mEnchant.empty() && armor.mData.mHealth > 0
                            && (!preferTr || (armor.mId.is<ESM::StringRefId>() && armor.mId.getRefIdString().starts_with("T_"))))
                        { selected = &armor; break; }
                    if (selected) break;
                }
                require(selected, "Combined fixture has no plain cuirass");
                npc.mInventory.mList.push_back({1, selected->mId});
                std::cout << "combined armor=" << selected->mId << '\n';
            }
            if (interruptedCasts)
            {
                npc.mNpdt.mHealth = npc.mNpdt.mMana = npc.mNpdt.mFatigue = 100;
                for (auto& attribute : npc.mNpdt.mAttributes) attribute = 40;
            }
            if ((statDrains || expandedEffects) && !npcRanged)
            {
                // Synthetic records exercise generic argument handling using real MGEF/KF resources.
                drainMagickaMultiplier = base.store().get<ESM::GameSetting>().find("fNPCbaseMagickaMult")->mValue.getFloat();
                npc.mSpells.mList.clear(); npc.mInventory.mList.clear();
                for (auto& attribute : npc.mNpdt.mAttributes) attribute = 40;
                npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Willpower)] = 0;
                npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Luck)] = 0;
                npc.mNpdt.mHealth = npc.mNpdt.mMana = npc.mNpdt.mFatigue = 100;
                ESM::Spell drain; drain.blank(); drain.mId = ESM::RefId::stringRefId("stat_drain");
                drain.mData.mType = ESM::Spell::ST_Spell; drain.mData.mFlags = ESM::Spell::F_Always;
                drain.mData.mCost = 1;
                drain.mEffects.populate({
                    {ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 0, 1, 30, 30},
                    {ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Intelligence, ESM::RT_Self, 0, 2, 10, 10},
                    {ESM::MagicEffect::DrainSkill, ESM::Skill::ShortBlade, {}, ESM::RT_Self, 0, 2, 70, 70},
                    {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 0, 2, 5, 5}});
                npc.mSpells.mList.push_back(drain.mId);
                out.startRecord(ESM::Spell::sRecordId, 0); drain.save(out); out.endRecord(ESM::Spell::sRecordId);
                ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = ESM::RefId::stringRefId("stat_drain_item");
                enchantment.mData.mType = ESM::Enchantment::WhenUsed;
                enchantment.mData.mCost = 1; enchantment.mData.mCharge = 20; enchantment.mEffects = drain.mEffects;
                out.startRecord(ESM::Enchantment::sRecordId, 0); enchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                ESM::Clothing item; item.blank(); item.mId = enchantment.mId;
                item.mData.mType = ESM::Clothing::Shirt; item.mEnchant = enchantment.mId;
                out.startRecord(ESM::Clothing::sRecordId, 0); item.save(out); out.endRecord(ESM::Clothing::sRecordId);
                npc.mInventory.mList.push_back({1, item.mId});
                drain.mId = ESM::RefId::stringRefId("stat_drain_warded");
                drain.mEffects.mList.pop_back(); // All remaining effects are resistible drains.
                drain.mEffects.mList.insert(drain.mEffects.mList.begin(),
                    {{ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Self, 0, 1, 100, 100}});
                npc.mSpells.mList.push_back(drain.mId);
                out.startRecord(ESM::Spell::sRecordId, 0); drain.save(out); out.endRecord(ESM::Spell::sRecordId);
            }
            if ((expandedEffects || effectFamily == "door-magic" || effectFamily == "player-travel") && !npcRanged)
            {
                const auto spell = [&](std::string_view name, std::vector<ESM::ENAMstruct> effects, bool item = false) {
                    ESM::Spell record; record.blank(); record.mId = ESM::RefId::stringRefId(name);
                    record.mData.mType = name == "travel_power" ? ESM::Spell::ST_Power : ESM::Spell::ST_Spell; record.mData.mFlags = ESM::Spell::F_Always;
                    record.mData.mCost = movementEffects && effectFamily != "door-magic" ? 0 : 5;
                    if (name == "travel_power") record.mData.mCost = 0;
                    record.mEffects.populate(effects);
                    npc.mSpells.mList.push_back(record.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); record.save(out); out.endRecord(ESM::Spell::sRecordId);
                    if (!item) return;
                    ESM::Enchantment enchantment; enchantment.blank(); enchantment.mId = record.mId;
                    enchantment.mData.mType = ESM::Enchantment::WhenUsed;
                    enchantment.mData.mCost = 5; enchantment.mData.mCharge = 100; enchantment.mEffects = record.mEffects;
                    out.startRecord(ESM::Enchantment::sRecordId, 0); enchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    ESM::Clothing clothing; clothing.blank(); clothing.mId = record.mId;
                    clothing.mData.mType = ESM::Clothing::Shirt; clothing.mEnchant = record.mId;
                    out.startRecord(ESM::Clothing::sRecordId, 0); clothing.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    npc.mInventory.mList.push_back({1, clothing.mId});
                };
                const auto effect = [](ESM::RefId id, int range, int duration, int magnitude) {
                    return ESM::ENAMstruct{id, {}, {}, range, 0, duration, magnitude, magnitude};
                };
                spell("expanded_drain", {effect(ESM::MagicEffect::DrainHealth, ESM::RT_Self, 1, 10),
                    effect(ESM::MagicEffect::DrainMagicka, ESM::RT_Self, 1, 120),
                    effect(ESM::MagicEffect::DrainFatigue, ESM::RT_Self, 1, 10)}, true);
                spell("expanded_absorb", {effect(ESM::MagicEffect::AbsorbHealth, ESM::RT_Touch, 1, 6),
                    effect(ESM::MagicEffect::AbsorbMagicka, ESM::RT_Touch, 1, 6),
                    effect(ESM::MagicEffect::AbsorbFatigue, ESM::RT_Touch, 1, 6),
                    {ESM::MagicEffect::AbsorbAttribute, {}, ESM::Attribute::Strength, ESM::RT_Touch, 0, 1, 10, 10},
                    {ESM::MagicEffect::AbsorbSkill, ESM::Skill::ShortBlade, {}, ESM::RT_Touch, 0, 1, 15, 15}}, true);
                spell("expanded_reflect", {effect(ESM::MagicEffect::Reflect, ESM::RT_Self, 2, 100)});
                spell("expanded_absorption", {effect(ESM::MagicEffect::SpellAbsorption, ESM::RT_Self, 2, 100)});
                spell("expanded_paralyze", {effect(ESM::MagicEffect::Paralyze, ESM::RT_Touch, 1, 0)}, true);
                spell("expanded_paralyze_self", {effect(ESM::MagicEffect::Paralyze, ESM::RT_Self, 1, 0)});
                spell("expanded_ward", {effect(ESM::MagicEffect::ResistParalysis, ESM::RT_Self, 2, 100)});
                if (effectFamily == "door-magic")
                {
                    if (objectSpells)
                    {
                        spell("door_spell_lock", {effect(ESM::MagicEffect::Lock, ESM::RT_Target, 0, 50),
                            effect(ESM::MagicEffect::Telekinesis, ESM::RT_Self, 10, 20),
                            effect(ESM::MagicEffect::Mark, ESM::RT_Self, 0, 0)});
                        spell("door_spell_open", {effect(ESM::MagicEffect::Open, ESM::RT_Target, 0, 50),
                            effect(ESM::MagicEffect::RestoreHealth, ESM::RT_Self, 0, 1)});
                        spell("door_spell_mixed_travel", {effect(ESM::MagicEffect::Lock, ESM::RT_Target, 0, 50),
                            effect(ESM::MagicEffect::Mark, ESM::RT_Self, 0, 0)});
                        spell("door_spell_area", {{ESM::MagicEffect::Lock, {}, {}, ESM::RT_Target, 8, 0, 20, 20},
                            {ESM::MagicEffect::Open, {}, {}, ESM::RT_Target, 8, 0, 10, 10},
                            effect(ESM::MagicEffect::RestoreHealth, ESM::RT_Self, 0, 1)});
                    }
                    else spell("door_spell_lock", {effect(ESM::MagicEffect::Lock, ESM::RT_Touch, 0, 50)});
                    if (!objectSpells) spell("door_spell_open", {effect(ESM::MagicEffect::Open, ESM::RT_Touch, 0, 50)});
                }
                if (summons && summonProfile != "summons-integrated-resources")
                {
                    if (summonProfile == "summons-integrated-scheduling")
                        spell("summon_lifecycle", {effect(summonEffect, ESM::RT_Self, 180, 0),
                            effect(ESM::MagicEffect::BoundDagger, ESM::RT_Self, 180, 0),
                            effect(ESM::MagicEffect::FortifyHealth, ESM::RT_Self, 180, 10),
                            effect(ESM::MagicEffect::DamageHealth, ESM::RT_Self, 30, 1),
                            effect(ESM::MagicEffect::StuntedMagicka, ESM::RT_Self, 60, 0)});
                    else spell("summon_lifecycle", {effect(summonEffect, ESM::RT_Self, 30, 0)});
                    if (playerLives)
                    {
                        spell("life_owned", {effect(summonEffect, ESM::RT_Self, 30, 0),
                            effect(ESM::MagicEffect::BoundLongsword, ESM::RT_Self, 30, 0)});
                        spell("life_links", {effect(ESM::MagicEffect::CommandCreature, ESM::RT_Touch, 30, 100),
                            effect(ESM::MagicEffect::Soultrap, ESM::RT_Touch, 30, 0),
                            effect(ESM::MagicEffect::AbsorbHealth, ESM::RT_Touch, 30, 1)});
                        spell("life_kill", {effect(ESM::MagicEffect::DamageHealth, ESM::RT_Touch, 0, 1000)});
                        if (committedBodies)
                        {
                            auto area = effect(ESM::MagicEffect::DamageHealth, ESM::RT_Touch, 0, 1000);
                            area.mArea = 30; spell("body_area_kill", {area});
                        }
                    }
                    auto creature = *base.store().get<ESM::Creature>().find(MWMechanics::getSummonedCreature(summonEffect, base.store()));
                    creature.mId = ESM::RefId::stringRefId("summon_lifecycle_body");
                    if (summonProfile != "summons-integrated-disease") creature.mScript = {};
                    if (summonProfile == "summons-integrated")
                    {
                        creature.mSpells.mList.clear();
                        creature.mFlags |= ESM::Creature::Bipedal | ESM::Creature::Weapon;
                        creature.mInventory.mList = {{1, ESM::RefId::stringRefId("iron shortsword")}};
                    }
                    if (summonProfile == "summons-integrated-flying")
                    {
                        // Stock Winged Twilight has walking flags despite its winged
                        // body. Exercise that same authored body with intrinsic flight.
                        creature.mFlags |= ESM::Creature::Flies;
                        creature.mFlags &= ~ESM::Creature::Walks;
                    }
                    if (summonProfile == "summons-integrated-ranged")
                    {
                        creature.mInventory.mList = {{1, ESM::RefId::stringRefId("long bow")},
                            {100, ESM::RefId::stringRefId("steel arrow")}};
                    }
                    std::cout << "summon stock body=" << creature.mModel << " flags=" << unsigned(creature.mFlags)
                        << " spells=" << creature.mSpells.mList.size() << " inventory=" << creature.mInventory.mList.size() << '\n';
                    creature.mData.mHealth = 1000; creature.mData.mFatigue = 1000;
                    creature.mData.mCombat = 100; creature.mAiData.mFight = creature.mAiData.mFlee = 0;
                    out.startRecord(ESM::Creature::sRecordId, 0); creature.save(out); out.endRecord(ESM::Creature::sRecordId);
                    auto setting = *base.store().get<ESM::GameSetting>().find(MWMechanics::summonSetting(summonEffect));
                    setting.mValue.setString(creature.mId.getRefIdString());
                    out.startRecord(ESM::GameSetting::sRecordId, 0); setting.save(out); out.endRecord(ESM::GameSetting::sRecordId);
                }
                if (boundEquipment)
                {
                    for (size_t i = 0; i < boundEffects.size(); ++i)
                    {
                        const std::string name = "travel_bound_" + std::to_string(i);
                        spell(name, {effect(boundEffects[i], ESM::RT_Self, 3, 0)});
                        spell(name + "_overlap", {effect(boundEffects[i], ESM::RT_Self, 8, 0)});
                        spell(name + "_touch", {effect(boundEffects[i], ESM::RT_Touch, 3, 0)});
                    }
                    spell("travel_bound_dispel", {effect(ESM::MagicEffect::Dispel, ESM::RT_Self, 0, 100)});
                    spell("travel_bound_extra", {effect(ESM::MagicEffect::ExtraSpell, ESM::RT_Self, 3, 0)});
                    spell("travel_bound_extra_overlap", {effect(ESM::MagicEffect::ExtraSpell, ESM::RT_Self, 8, 0)});
                    spell("travel_bound_death", {effect(ESM::MagicEffect::BoundGloves, ESM::RT_Self, 30, 0),
                        effect(ESM::MagicEffect::DamageHealth, ESM::RT_Self, 0, 1000)});
                    spell("travel_bound_ordered", {effect(ESM::MagicEffect::BoundDagger, ESM::RT_Self, 3, 0),
                        effect(ESM::MagicEffect::DisintegrateWeapon, ESM::RT_Self, 0, 1000)});
                    spell("travel_bound_replacement", {effect(ESM::MagicEffect::BoundLongsword, ESM::RT_Self, 3, 0),
                        effect(ESM::MagicEffect::DisintegrateWeapon, ESM::RT_Self, 0, 25),
                        effect(ESM::MagicEffect::BoundMace, ESM::RT_Self, 3, 0)});
                    spell("travel_bound_used", {effect(ESM::MagicEffect::BoundGloves, ESM::RT_Self, 3, 0)}, true);
                    ESM::Enchantment permanent; permanent.blank();
                    permanent.mId = ESM::RefId::stringRefId("travel_bound_permanent");
                    permanent.mData.mType = ESM::Enchantment::ConstantEffect;
                    permanent.mEffects.populate({effect(ESM::MagicEffect::BoundBoots, ESM::RT_Self, 1, 0)});
                    out.startRecord(ESM::Enchantment::sRecordId, 0); permanent.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    auto ring = *base.store().get<ESM::Clothing>().find(ESM::RefId::stringRefId("common_shirt_01"));
                    ring.mId = permanent.mId; ring.mEnchant = permanent.mId; ring.mScript = {};
                    ring.mData.mValue = 0; // Ordinary shirt wins stock startup selection.
                    out.startRecord(ESM::Clothing::sRecordId, 0); ring.save(out); out.endRecord(ESM::Clothing::sRecordId);
                }
                if (effectFamily == "player-travel")
                {
                    if (objectTravel)
                    {
                        spell("travel_divine", {effect(ESM::MagicEffect::DivineIntervention, ESM::RT_Self, 0, 0)});
                        spell("travel_almsivi", {effect(ESM::MagicEffect::AlmsiviIntervention, ESM::RT_Self, 0, 0)});
                    }
                    if (objectSoul)
                    {
                        spell("travel_soul_kill", {effect(ESM::MagicEffect::Soultrap, ESM::RT_Touch, 30, 0),
                            effect(ESM::MagicEffect::DamageHealth, ESM::RT_Touch, 0, 20)});
                    }
                    spell("travel_mixed_mark", {effect(ESM::MagicEffect::Shield, ESM::RT_Self, 2, 9),
                        effect(ESM::MagicEffect::Mark, ESM::RT_Self, 0, 0)});
                    spell("travel_recall_mark", {effect(ESM::MagicEffect::Recall, ESM::RT_Self, 0, 0),
                        effect(ESM::MagicEffect::Mark, ESM::RT_Self, 0, 0)});
                    if (spellCompleteness)
                    {
                        if (genericTargets)
                        {
                            std::vector<ESM::ENAMstruct> wide(8, effect(ESM::MagicEffect::Lock, ESM::RT_Self, 0, 0));
                            auto large = effect(ESM::MagicEffect::Shield, ESM::RT_Self, 4000, 2000);
                            large.mArea = 65; wide.push_back(large);
                            spell("target_wide", wide);
                            spell("target_object", {effect(ESM::MagicEffect::Lock, ESM::RT_Target, 0, 23)});
                            spell("target_recipient", {effect(ESM::MagicEffect::Lock, ESM::RT_Target, 0, 0),
                                effect(ESM::MagicEffect::Soultrap, ESM::RT_Target, 10, 0),
                                effect(ESM::MagicEffect::Shield, ESM::RT_Target, 10, 13)});
                            auto areaEffect = effect(ESM::MagicEffect::Shield, ESM::RT_Target, 10, 19);
                            areaEffect.mArea = 20;
                            spell("target_area", {areaEffect});
                        }
                        spell("travel_power", {effect(ESM::MagicEffect::Shield, ESM::RT_Self, 4, 11)});
                        spell("travel_absorb", {effect(ESM::MagicEffect::SpellAbsorption, ESM::RT_Self, 20, 100)});
                        spell("travel_actor_noop", {effect(ESM::MagicEffect::Lock, ESM::RT_Touch, 0, 10),
                            effect(ESM::MagicEffect::Mark, ESM::RT_Touch, 0, 0),
                            effect(ESM::MagicEffect::Shield, ESM::RT_Touch, 2, 13)});
                    }
                    spell("travel_mark", {effect(ESM::MagicEffect::Mark, ESM::RT_Self, 0, 0)});
                    spell("travel_recall", {effect(ESM::MagicEffect::Recall, ESM::RT_Self, 0, 0)});
                    for (const auto [id, body] : {
                            std::pair{"travel_disable", "DisableTeleporting\n"},
                            {"travel_enable", "EnableTeleporting\n"},
                            {"travel_invalid", "DisableTeleporting\nModHealth 10\n"}})
                    {
                        ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId(id);
                        script.mScriptText = "Begin " + std::string(id) + "\n" + body + "End " + id + "\n";
                        out.startRecord(ESM::Script::sRecordId, 0); script.save(out);
                        out.endRecord(ESM::Script::sRecordId);
                    }
                }
                if (effectFamily == "rest-recovery")
                {
                    spell("rest_stunted", {effect(ESM::MagicEffect::StuntedMagicka, ESM::RT_Self, 30, 1)});
                    spell("rest_stunted_long", {effect(ESM::MagicEffect::StuntedMagicka, ESM::RT_Self, 300, 1)});
                }
                if (effectFamily == "disintegration")
                {
                    spell("dis_weapon", {effect(ESM::MagicEffect::DisintegrateWeapon, ESM::RT_Self, 0, 1000)});
                    spell("dis_armor", {effect(ESM::MagicEffect::DisintegrateArmor, ESM::RT_Self, 0, 20)});
                    spell("dis_armor_tick", {effect(ESM::MagicEffect::DisintegrateArmor, ESM::RT_Self, 2, 15)});
                }
                if (effectFamily == "concealment")
                {
                    spell("conceal_invisibility", {effect(ESM::MagicEffect::Invisibility, ESM::RT_Self, 2, 0)});
                    spell("conceal_chameleon", {effect(ESM::MagicEffect::Chameleon, ESM::RT_Self, 2, 75)});
                }
                if (effectFamily == "constant-concealment")
                    spell("conceal_action", {effect(ESM::MagicEffect::Chameleon, ESM::RT_Self, 2, 25)});
                if (effectFamily == "visibility")
                {
                    spell("visibility_invisibility", {effect(ESM::MagicEffect::Invisibility, ESM::RT_Self, 8, 0)});
                    for (const auto id : {ESM::MagicEffect::Light, ESM::MagicEffect::NightEye,
                            ESM::MagicEffect::DetectAnimal, ESM::MagicEffect::DetectEnchantment,
                            ESM::MagicEffect::DetectKey})
                        spell("visibility_" + std::to_string(ESM::MagicEffect::refIdToIndex(id)),
                            {effect(id, ESM::RT_Self, 5, 20)});
                }
                if (effectFamily == "movement-effects" || neighborPhysics)
                    for (const auto id : {ESM::MagicEffect::WaterBreathing, ESM::MagicEffect::SwiftSwim,
                            ESM::MagicEffect::WaterWalking, ESM::MagicEffect::Burden,
                            ESM::MagicEffect::Feather, ESM::MagicEffect::Jump,
                            ESM::MagicEffect::Levitate, ESM::MagicEffect::SlowFall})
                    {
                        spell("movement_" + std::to_string(ESM::MagicEffect::refIdToIndex(id)),
                            {effect(id, ESM::RT_Self, 5, id == ESM::MagicEffect::WaterBreathing
                                || id == ESM::MagicEffect::WaterWalking ? 0 : 20)});
                        spell("movement_npc_" + std::to_string(ESM::MagicEffect::refIdToIndex(id)),
                            {effect(id, ESM::RT_Target, deepMovement && id == ESM::MagicEffect::WaterBreathing ? 15 : 5,
                                id == ESM::MagicEffect::WaterBreathing
                                || id == ESM::MagicEffect::WaterWalking ? 0
                                : id == ESM::MagicEffect::Burden ? 100 : 20)});
                    }
                if (aiDisposition || effectFamily == "ai-creature" || encounterProfile == "bow-aim-flight")
                {
                    npc.mAiData.mFight = npcRanged ? 100 : socialLifecycle ? 50 : 20;
                    npc.mAiData.mFlee = 0;
                    if (aiDisposition) npc.mAiData.mAlarm = socialLifecycle ? 50 : 100;
                    npc.mNpdt.mDisposition = 50; npc.mNpdt.mHealth = 200;
                    if (aiDisposition)
                        npc.mFaction = ESM::RefId::stringRefId("ai_test_faction");
                    for (const auto id : {ESM::MagicEffect::Charm, ESM::MagicEffect::CalmHumanoid,
                            ESM::MagicEffect::CalmCreature, ESM::MagicEffect::FrenzyHumanoid,
                            ESM::MagicEffect::FrenzyCreature, ESM::MagicEffect::DemoralizeHumanoid,
                            ESM::MagicEffect::DemoralizeCreature, ESM::MagicEffect::RallyHumanoid,
                            ESM::MagicEffect::RallyCreature, ESM::MagicEffect::CommandHumanoid,
                            ESM::MagicEffect::CommandCreature, ESM::MagicEffect::TurnUndead})
                    {
                        const int magnitude = effectFamily == "neighbor-disposition"
                            && (id == ESM::MagicEffect::FrenzyHumanoid
                                || id == ESM::MagicEffect::DemoralizeHumanoid
                                || id == ESM::MagicEffect::RallyHumanoid) ? 300 : 100;
                        if (effectFamily == "neighbor-disposition" && id == ESM::MagicEffect::RallyHumanoid)
                            spell("ai_" + std::to_string(ESM::MagicEffect::refIdToIndex(id)),
                                {effect(ESM::MagicEffect::DemoralizeHumanoid, ESM::RT_Target, 5, 300),
                                    effect(id, ESM::RT_Target, 5, magnitude)});
                        else
                        {
                            auto applied = effect(id, ESM::RT_Target, 5, magnitude);
                            if (neighborCreature) applied.mArea = 20;
                            spell("ai_" + std::to_string(ESM::MagicEffect::refIdToIndex(id)), {applied});
                        }
                    }
                    spell("ai_calm_stack", {effect(ESM::MagicEffect::CalmHumanoid, ESM::RT_Target, 5, 25)});
                    spell("ai_calm_creature_stack", {effect(ESM::MagicEffect::CalmCreature, ESM::RT_Target, 5, 25)});
                    spell("ai_hurt", {effect(ESM::MagicEffect::DamageHealth, ESM::RT_Target, 0, 170)});
                    if (neighborCreature)
                    {
                        spell("npc_command_creature_area", {{ESM::MagicEffect::CommandCreature,
                            {}, {}, ESM::RT_Target, 20, 5, 100, 100}});
                        spell("npc_command_kill", {effect(ESM::MagicEffect::DamageHealth,
                            ESM::RT_Target, 0, 1000)});
                    }
                    spell("ai_flee_force", {effect(effectFamily == "ai-creature"
                        ? ESM::MagicEffect::FrenzyCreature : ESM::MagicEffect::FrenzyHumanoid,
                        ESM::RT_Target, 5, 100), effect(effectFamily == "ai-creature"
                        ? ESM::MagicEffect::DemoralizeCreature : ESM::MagicEffect::DemoralizeHumanoid,
                        ESM::RT_Target, 5, 300)});
                    if (aiDisposition)
                    {
                        spell("ai_charm_dialogue", {effect(ESM::MagicEffect::Charm, ESM::RT_Target, 20, 35)});
                        spell("ai_item_charm", {effect(ESM::MagicEffect::Charm, ESM::RT_Target, 5, 40)}, true);
                        spell("ai_charm_fight", {effect(ESM::MagicEffect::FrenzyHumanoid, ESM::RT_Target, 5, 100),
                            effect(ESM::MagicEffect::Charm, ESM::RT_Target, 5, 100)});
                        if (socialLifecycle)
                            spell("social_temporary", {{ESM::MagicEffect::FortifyAttribute, {},
                                ESM::Attribute::Strength, ESM::RT_Self, 0, 30, 20, 20}}, true);
                    }
                    ESM::Enchantment passive; passive.blank();
                    passive.mId = ESM::RefId::stringRefId("ai_constant_rally");
                    passive.mData.mType = ESM::Enchantment::ConstantEffect;
                    passive.mEffects.populate({effect(effectFamily == "ai-creature"
                        ? ESM::MagicEffect::RallyCreature : ESM::MagicEffect::RallyHumanoid,
                        ESM::RT_Self, 0, 20)});
                    out.startRecord(ESM::Enchantment::sRecordId, 0); passive.save(out);
                    out.endRecord(ESM::Enchantment::sRecordId);
                    auto shirt = *base.store().get<ESM::Clothing>().find(
                        ESM::RefId::stringRefId("common_shirt_01"));
                    shirt.mId = passive.mId; shirt.mEnchant = passive.mId;
                    shirt.mScript = {}; shirt.mData.mValue = 100;
                    out.startRecord(ESM::Clothing::sRecordId, 0); shirt.save(out);
                    out.endRecord(ESM::Clothing::sRecordId);
                    if (effectFamily == "ai-creature")
                    {
                        ESM::Armor shield; shield.blank();
                        shield.mId = ESM::RefId::stringRefId("ai_constant_rally_shield");
                        shield.mData.mType = ESM::Armor::Shield;
                        shield.mData.mHealth = 100; shield.mData.mValue = 100;
                        shield.mData.mArmor = 10; shield.mEnchant = passive.mId;
                        out.startRecord(ESM::Armor::sRecordId, 0); shield.save(out);
                        out.endRecord(ESM::Armor::sRecordId);
                    }
                    ESM::Spell ability; ability.blank();
                    ability.mId = ESM::RefId::stringRefId("ai_passive_rally");
                    ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({effect(effectFamily == "ai-creature"
                        ? ESM::MagicEffect::RallyCreature : ESM::MagicEffect::RallyHumanoid,
                        ESM::RT_Self, 0, 10)});
                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out);
                    out.endRecord(ESM::Spell::sRecordId);
                    if (aiDisposition)
                    {
                        ability.mId = ESM::RefId::stringRefId("ai_passive_charm");
                        ability.mEffects.populate({effect(ESM::MagicEffect::Charm, ESM::RT_Self, 0, 10)});
                        out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out);
                        out.endRecord(ESM::Spell::sRecordId);
                    }
                    std::erase_if(npc.mInventory.mList, [](const auto& item) {
                        return item.mItem == ESM::RefId::stringRefId("common_shirt_01");
                    });
                    npc.mInventory.mList.push_back({1, shirt.mId});
                }
                if (effectFamily == "persistent-conditions" || specialConditions)
                {
                    auto transfer = *base.store().get<ESM::GameSetting>().find("fDiseaseXferChance");
                    transfer.mValue.setFloat(100.f);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); transfer.save(out); out.endRecord(ESM::GameSetting::sRecordId);
                    for (const auto [name, type] : {std::pair{"persistent_common", ESM::Spell::ST_Disease},
                            {"persistent_blight", ESM::Spell::ST_Blight}, {"persistent_curse", ESM::Spell::ST_Curse}})
                    {
                        if (specialConditions) continue;
                        ESM::Spell condition; condition.blank(); condition.mId = ESM::RefId::stringRefId(name);
                        condition.mData.mType = type;
                        condition.mEffects.populate({{ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Strength,
                            ESM::RT_Self, 0, 0, 2, 5}, effect(ESM::MagicEffect::FortifyMagicka, ESM::RT_Self, 0, 3)});
                        if (type == ESM::Spell::ST_Disease)
                            condition.mEffects.mList.front().mData = effect(ESM::MagicEffect::Poison, ESM::RT_Self, 0, 1);
                        npc.mSpells.mList.push_back(condition.mId);
                        out.startRecord(ESM::Spell::sRecordId, 0); condition.save(out); out.endRecord(ESM::Spell::sRecordId);
                    }
                    spell("persistent_selective", {effect(ESM::MagicEffect::CurePoison, ESM::RT_Self, 0, 0)}, true);
                    spell("whole_common", {effect(ESM::MagicEffect::CureCommonDisease, ESM::RT_Self, 0, 0)}, true);
                    spell("whole_blight", {effect(ESM::MagicEffect::CureBlightDisease, ESM::RT_Self, 0, 0)}, true);
                    spell("whole_curse", {effect(ESM::MagicEffect::RemoveCurse, ESM::RT_Self, 0, 1)}, true);
                    spell("contact_ward", {effect(ESM::MagicEffect::ResistCommonDisease, ESM::RT_Self, 300, 100),
                        effect(ESM::MagicEffect::ResistBlightDisease, ESM::RT_Self, 300, 100)}, true);
                    spell("contact_weakness", {effect(ESM::MagicEffect::WeaknessToCommonDisease, ESM::RT_Self, 300, 100),
                        effect(ESM::MagicEffect::WeaknessToBlightDisease, ESM::RT_Self, 300, 100)}, true);
                    if (specialConditions)
                    {
                        for (const auto [name, type, marker] : {
                                std::tuple{"special_corprus", ESM::Spell::ST_Blight, ESM::MagicEffect::Corprus},
                                std::tuple{"special_vampire", ESM::Spell::ST_Disease, ESM::MagicEffect::Vampirism}})
                        {
                            ESM::Spell condition; condition.blank(); condition.mId = ESM::RefId::stringRefId(name);
                            condition.mData.mType = type;
                            if (marker == ESM::MagicEffect::Corprus)
                                condition.mEffects.populate({effect(marker, ESM::RT_Self, 0, 0),
                                    {ESM::MagicEffect::DamageAttribute, {}, ESM::Attribute::Strength,
                                        ESM::RT_Self, 0, 0, 4, 4},
                                    {ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Intelligence,
                                        ESM::RT_Self, 0, 0, 3, 3}});
                            else condition.mEffects.populate({effect(marker, ESM::RT_Self, 0, 0)});
                            npc.mSpells.mList.push_back(condition.mId);
                            out.startRecord(ESM::Spell::sRecordId, 0); condition.save(out); out.endRecord(ESM::Spell::sRecordId);
                        }
                        spell("special_cure", {effect(ESM::MagicEffect::CureCorprusDisease, ESM::RT_Self, 0, 0)}, true);
                        spell("special_ward", {effect(ESM::MagicEffect::ResistCorprusDisease, ESM::RT_Self, 30, 100)}, true);
                        spell("special_weakness", {effect(ESM::MagicEffect::WeaknessToCorprusDisease, ESM::RT_Self, 30, 50)}, true);
                        spell("special_sun", {effect(ESM::MagicEffect::SunDamage, ESM::RT_Self, 0, 10)}, true);
                    }
                }
                if (effectFamily == "condition-cures")
                {
                    for (const auto condition : {ESM::MagicEffect::Poison, ESM::MagicEffect::Paralyze})
                    {
                        const bool poison = condition == ESM::MagicEffect::Poison;
                        const std::string name = poison ? "cure_poison" : "cure_paralysis";
                        const auto cure = poison ? ESM::MagicEffect::CurePoison : ESM::MagicEffect::CureParalyzation;
                        spell(name, {effect(cure, ESM::RT_Touch, 0, 0)}, true);
                        spell(name + "_source", {effect(condition, ESM::RT_Touch, 10, poison ? 3 : 0),
                            effect(ESM::MagicEffect::FortifyHealth, ESM::RT_Touch, 10, 12)}, true);
                        spell(name + "_ordered", {effect(condition, ESM::RT_Touch, 10, poison ? 3 : 0),
                            effect(cure, ESM::RT_Touch, 0, 0),
                            effect(condition, ESM::RT_Touch, 10, poison ? 3 : 0)}, true);
                    }
                }
                spell("expanded_dispel", {effect(ESM::MagicEffect::Dispel, ESM::RT_Self, 0, 100)});
                spell("expanded_damage", {effect(ESM::MagicEffect::DamageHealth, ESM::RT_Touch, 0, 10)});
                if (projectileNeighbors)
                    spell("neighbor_bolt", {effect(ESM::MagicEffect::DamageHealth, ESM::RT_Target, 0, 10)});
                spell("expanded_lethal", {effect(ESM::MagicEffect::DrainHealth, ESM::RT_Touch, 1, 1000)});
                // Live presentation fixture: expiry restores fatigue and permits the authored get-up tail.
                spell("expanded_knockout", {effect(ESM::MagicEffect::DrainFatigue, ESM::RT_Self, 10, 1000)});
                spell("expanded_knockout_touch", {effect(ESM::MagicEffect::DrainFatigue, ESM::RT_Touch, 10, 1000)});
                if (!effectFamily.empty()) for (const auto id : familyEffects)
                {
                    auto entry = effect(id, ESM::RT_Self, 1, 12);
                    if (id == ESM::MagicEffect::DamageAttribute || id == ESM::MagicEffect::RestoreAttribute)
                        entry.mAttribute = ESM::Attribute::Strength;
                    if (id == ESM::MagicEffect::DamageSkill || id == ESM::MagicEffect::RestoreSkill)
                        entry.mSkill = ESM::Skill::ShortBlade;
                    const auto name = "family_" + std::to_string(ESM::MagicEffect::refIdToIndex(id));
                    spell(name, {entry}, true);
                    entry.mDuration = 0; spell(name + "_instant", {entry});
                    entry.mDuration = 1; entry.mRange = ESM::RT_Touch; spell(name + "_touch", {entry});
                    if (id == ESM::MagicEffect::FireShield || id == ESM::MagicEffect::LightningShield || id == ESM::MagicEffect::FrostShield)
                    {
                        entry.mDuration = 10; entry.mRange = ESM::RT_Self; spell(name + "_melee", {entry});
                        entry.mRange = ESM::RT_Touch; spell(name + "_melee_touch", {entry}); entry.mRange = ESM::RT_Self;
                        entry.mDuration = 1;
                        const auto damageId = id == ESM::MagicEffect::FireShield ? ESM::MagicEffect::FireDamage
                            : id == ESM::MagicEffect::LightningShield ? ESM::MagicEffect::ShockDamage : ESM::MagicEffect::FrostDamage;
                        spell(name + "_resistance", {entry, entry, effect(damageId, ESM::RT_Self, 0, 10)});
                    }
                }
            }
            if (interruptedCasts) for (bool lethal : {false, true})
            {
                ESM::Spell damage; damage.blank();
                damage.mId = ESM::RefId::stringRefId(lethal ? "interrupt_health" : "interrupt_fatigue");
                damage.mData.mType = ESM::Spell::ST_Spell; damage.mData.mFlags = ESM::Spell::F_Always;
                damage.mData.mCost = 1;
                damage.mEffects.populate({{lethal ? ESM::MagicEffect::DamageHealth : ESM::MagicEffect::DamageFatigue,
                    {}, {}, ESM::RT_Self, 0, 1, 1000, 1000}});
                npc.mSpells.mList.push_back(damage.mId);
                out.startRecord(ESM::Spell::sRecordId, 0); damage.save(out); out.endRecord(ESM::Spell::sRecordId);
                if (!lethal)
                {
                    damage.mId = ESM::RefId::stringRefId("interrupt_touch");
                    damage.mEffects.populate({{ESM::MagicEffect::DamageFatigue, {}, {}, ESM::RT_Touch, 0, 0, 1000, 1000}});
                    npc.mSpells.mList.push_back(damage.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); damage.save(out); out.endRecord(ESM::Spell::sRecordId);
                }
            }
            if (castingInterference)
            {
                for (auto& skill : npc.mNpdt.mSkills) skill = 100;
                npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Willpower)] = 0;
                npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Luck)] = 0;
                // Stock MGEF records, including Silence's NoMagnitude flag.
                for (bool silence : {false, true}) for (bool brief : {false, true})
                {
                    ESM::Spell interference; interference.blank();
                    interference.mId = ESM::RefId::stringRefId(std::string("interference_")
                        + (silence ? "silence" : "sound") + (brief ? "_brief" : ""));
                    interference.mData.mType = ESM::Spell::ST_Spell;
                    interference.mData.mFlags = ESM::Spell::F_Always; interference.mData.mCost = 1;
                    interference.mEffects.populate({{silence ? ESM::MagicEffect::Silence : ESM::MagicEffect::Sound,
                        {}, {}, ESM::RT_Touch, 0, brief ? 0 : 2, silence ? 0 : 1000, silence ? 0 : 1000}});
                    npc.mSpells.mList.push_back(interference.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); interference.save(out); out.endRecord(ESM::Spell::sRecordId);
                }
            }
            if (boundEquipment)
            {
                // Exercise the stock carried-left exception independently of
                // NPC auto-selection, which normally chooses an armor shield.
                MWClass::registerClasses();
                struct ExtraSpellInventory : MWWorld::InventoryStore { using ContainerStore::addNewStack; } extraInventory;
                Misc::Rng::Generator extraRng{0}; extraInventory.fill({}, {}, extraRng);
                MWWorld::ManualRef actor(base.store(), ESM::RefId::stringRefId("player")),
                    torch(base.store(), ESM::RefId::stringRefId("torch"));
                const auto light = extraInventory.addNewStack(torch.getPtr(), 1);
                const MWWorld::ContainerStoreStackContext stackContext{base.store(), [](const auto&) {},
                    [](const MWWorld::Ptr& item, int count) {
                        item.getCellRef() = item.getCellRef().copyWithCount(item.getCellRef().getCount() - count);
                    }, [](const MWWorld::Ptr& item) { item.getCellRef() = item.getCellRef().copyWithCount(0); }};
                const MWWorld::InventoryStoreEquipmentContext equipmentContext{stackContext, actor.getPtr(), {},
                    [](const auto&, const auto&) {}, [](const auto&) {}};
                extraInventory.equip(InventoryStore::Slot_CarriedLeft, light, equipmentContext);
                MWMechanics::applyExtraSpell(extraInventory, false,
                    [&](int slot) { extraInventory.unequipSlot(slot, equipmentContext); });
                require(extraInventory.getSlot(InventoryStore::Slot_CarriedLeft) == light,
                    "Stock ExtraSpell removed a non-armor carried-left torch");
                npc.mAiData.mFight = 0;
                if (summons) npc.mNpdt.mHealth = 1000;
                npc.mInventory.mList = {{2, ESM::RefId::stringRefId("iron shortsword")},
                    {1, ESM::RefId::stringRefId("iron dagger")},
                    {1, ESM::RefId::stringRefId("common_shirt_01")},
                    {1, ESM::RefId::stringRefId("common_pants_01")},
                    {1, ESM::RefId::stringRefId("travel_bound_used")},
                    {1, ESM::RefId::stringRefId("travel_bound_permanent")}};
                for (const int type : {ESM::Armor::Cuirass, ESM::Armor::Helmet, ESM::Armor::Boots,
                        ESM::Armor::Shield, ESM::Armor::LGauntlet, ESM::Armor::RGauntlet})
                    for (const auto& armor : base.store().get<ESM::Armor>())
                        if (armor.mData.mType == type && armor.mScript.empty() && armor.mEnchant.empty()
                            && armor.mData.mHealth > 0 && armor.mData.mArmor > 0)
                        { npc.mInventory.mList.push_back({1, armor.mId}); break; }
                for (size_t i = 0; i < boundEffects.size(); ++i)
                    for (const auto setting : MWMechanics::boundEquipmentSettings(boundEffects[i]))
                    {
                        const auto id = ESM::RefId::stringRefId(base.store().get<ESM::GameSetting>().find(setting)->mValue.getString());
                        if (const auto* armor = base.store().get<ESM::Armor>().search(id))
                            boundBeastRestricted[i] |= std::ranges::any_of(armor->mParts.mParts, [](const auto& part) {
                                return part.mPart == ESM::PRT_Head || part.mPart == ESM::PRT_LFoot || part.mPart == ESM::PRT_RFoot;
                            });
                    }
                // An ordinary same-record item must survive temporary ownership.
                npc.mInventory.mList.push_back({1, ESM::RefId::stringRefId(base.store().get<ESM::GameSetting>()
                    .find("sMagicBoundDaggerID")->mValue.getString())});
            }
            const auto observerAppearance = npc;
            auto aiPlayerSpells = npc.mSpells.mList;
            if (aiDisposition)
                aiPlayerSpells.push_back(ESM::RefId::stringRefId("ai_passive_charm"));
            if ((aiDisposition && !npcRanged) || effectFamily == "ai-creature")
            {
                npc.mSpells.mList.clear();
                npc.mSpells.mList.push_back(ESM::RefId::stringRefId("ai_passive_rally"));
                if (neighborCreature)
                    npc.mSpells.mList.push_back(ESM::RefId::stringRefId("npc_command_creature_area"));
            }
            if (aiDisposition)
                std::erase_if(npc.mInventory.mList, [](const auto& item) {
                    return item.mItem == ESM::RefId::stringRefId("ai_item_charm");
                });
            if (customBody)
            {
                const auto name = encounterProfile.substr(std::string_view("vanilla-knockdown-custom:").size());
                const auto& original = *base.store().get<ESM::NPC>().find(ESM::RefId::stringRefId(name));
                require(!original.mModel.empty(), "Custom body fixture requires an authored NPC model");
                npc.mModel = original.mModel; npc.mRace = original.mRace;
                npc.mHead = original.mHead; npc.mHair = original.mHair;
                npc.setIsMale(original.isMale());
                npc.mNpdt.mFatigue = 100;
                std::ofstream(scratch / "encounter.txt", std::ios::app)
                    << "actor npc_door_actor\ncustom " << name << "\nmodel " << npc.mModel
                    << "\nmelee weapononehand\n";
            }
            if (encounterProfile == "bow-desktop-recycling-flight") npc.mNpdt.mHealth = 25;
            if (worldCollision)
            {
                ESM::Miscellaneous obstruction; obstruction.blank();
                obstruction.mId = ESM::RefId::stringRefId("committed_obstruction");
                obstruction.mModel = "placement-obstruction.osgt";
                obstruction.mData.mWeight = 1;
                out.startRecord(ESM::Miscellaneous::sRecordId, 0); obstruction.save(out);
                out.endRecord(ESM::Miscellaneous::sRecordId);
                npc.mInventory.mList.push_back({7, obstruction.mId});
            }
            if (effectFamily != "elemental-shields" && effectFamily != "fortify-resources"
                && effectFamily != "persistent-conditions" && effectFamily != "disintegration"
                && effectFamily != "concealment" && effectFamily != "visibility"
                && effectFamily != "movement-effects" && !neighborPhysics
                && effectFamily != "constant-concealment" && !specialConditions)
            { out.startRecord(ESM::NPC::sRecordId, 0); npc.save(out); out.endRecord(ESM::NPC::sRecordId); }
            if (socialLifecycle)
            {
                auto witness = npc;
                witness.mId = ESM::RefId::stringRefId("npc_witness_alarm"); witness.mScript = {};
                witness.mAiData.mAlarm = 100;
                witness.mAiData.mFight = boundEquipment || objectSpells || projectileNeighbors || neighborPhysics ? 0 : 100;
                if (neighborCombat) witness.mNpdt.mHealth = summons ? 1000 : neighborPhysics ? 200 : 5;
                witness.mSpells.mList.clear();
                if (neighborCombat && !objectSpells && !npcRanged && effectFamily != "player-travel")
                    witness.mSpells.mList.push_back(ESM::RefId::stringRefId("ai_passive_rally"));
                witness.mInventory.mList.clear();
                if (effectFamily == "neighbor-pursuit" || effectFamily == "neighbor-disposition")
                    witness.mInventory.mList.push_back({5, ESM::RefId::stringRefId("iron shortsword")});
                out.startRecord(ESM::NPC::sRecordId, 0); witness.save(out);
                out.endRecord(ESM::NPC::sRecordId);
                if (neighborCreature)
                {
                    auto creature = *base.store().get<ESM::Creature>().find(ESM::RefId::stringRefId("dremora"));
                    require((creature.mFlags & ESM::Creature::Bipedal) && !(creature.mFlags & ESM::Creature::Flies),
                        "Neighbor creature fixture requires a walking biped");
                    creature.mId = ESM::RefId::stringRefId("neighbor_test_creature");
                    creature.mScript = {}; creature.mSpells.mList.clear(); creature.mInventory.mList.clear();
                    // Exercise ordinary creature ContainerStore death/respawn,
                    // rather than the dremora's optional weapon InventoryStore.
                    if (effectFamily == "neighbor-creature")
                    {
                        creature.mFlags &= ~ESM::Creature::Weapon;
                        creature.mInventory.mList.push_back({1, ESM::RefId::stringRefId("common_shirt_01")});
                    }
                    creature.mData.mHealth = playerLives ? 200 : 5;
                    creature.mData.mMana = 100; creature.mData.mFatigue = 100;
                    if (objectSoul) creature.mData.mSoul = 10;
                    creature.mData.mLevel = 1; creature.mAiData.mFight = 0;
                    creature.mData.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Agility)] = 0;
                    creature.mData.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Luck)] = 0;
                    creature.mData.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Willpower)] = 0;
                    out.startRecord(ESM::Creature::sRecordId, 0); creature.save(out);
                    out.endRecord(ESM::Creature::sRecordId);
                }
            }
            ESM::RefId placedActor = npc.mId;
            if (creatureEncounter)
            {
                auto creature = *base.store().get<ESM::Creature>().find(ESM::RefId::stringRefId("dremora"));
                require((creature.mFlags & ESM::Creature::Bipedal) != 0, "Creature fixture must be bipedal");
                creature.mId = placedActor = ESM::RefId::stringRefId("timeline_creature");
                creature.mScript = {}; creature.mSpells.mList.clear(); creature.mInventory.mList.clear();
                if (effectFamily == "ai-creature")
                {
                    creature.mInventory.mList.push_back({1, ESM::RefId::stringRefId("ai_constant_rally_shield")});
                    creature.mSpells.mList.push_back(ESM::RefId::stringRefId("ai_passive_rally"));
                }
                creature.mData.mHealth = 10000; creature.mData.mMana = 100; creature.mData.mFatigue = 100;
                for (auto& attribute : creature.mData.mAttributes) attribute = 40;
                creature.mData.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Agility)] = 0;
                creature.mData.mCombat = 100;
                if (effectFamily == "ai-creature") creature.mData.mType = ESM::Creature::Undead;
                if (effectFamily == "ai-creature")
                { creature.mAiData.mFight = 30; creature.mAiData.mFlee = 0; creature.mData.mHealth = 200; }
                out.startRecord(ESM::Creature::sRecordId, 0); creature.save(out); out.endRecord(ESM::Creature::sRecordId);
                std::ofstream(scratch / "encounter.txt", std::ios::app)
                    << "actor timeline_creature\ncreature dremora\nmodel " << creature.mModel << "\nmelee handtohand\n";
            }
            if (physicalKnockdown)
            {
                auto observer = observerAppearance;
                if (creatureEncounter || customBody)
                {
                    ESM::Spell spell; spell.blank(); spell.mId = ESM::RefId::stringRefId("expanded_knockout_touch");
                    spell.mData.mType = ESM::Spell::ST_Spell; spell.mData.mFlags = ESM::Spell::F_Always;
                    spell.mData.mCost = 1;
                    spell.mEffects.populate({{ESM::MagicEffect::DrainFatigue, {}, {}, ESM::RT_Touch, 0, 10, 1000, 1000}});
                    observer.mSpells.mList.push_back(spell.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); spell.save(out); out.endRecord(ESM::Spell::sRecordId);
                }
                observer.mId = ESM::RefId::stringRefId("npc_knockdown_observer");
                // Keep camera players above the stock knockdown damage threshold
                // while the independent NPC target retains its vulnerable stats.
                observer.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Agility)] = 255;
                out.startRecord(ESM::NPC::sRecordId, 0); observer.save(out); out.endRecord(ESM::NPC::sRecordId);
            }
            if (participantHits)
            {
                if (characterCreation)
                    for (bool femalePart : {false, true})
                        for (const auto& part : base.store().get<ESM::BodyPart>())
                            if (part.mRace == ESM::RefId::stringRefId("breton") && part.mData.mPart == ESM::BodyPart::MP_Head
                                && part.mData.mType == ESM::BodyPart::MT_Skin && !ESM::isFirstPersonBodyPart(part)
                                && !(part.mData.mFlags & ESM::BodyPart::BPF_NotPlayable)
                                && bool(part.mData.mFlags & ESM::BodyPart::BPF_Female) == femalePart)
                            {
                                auto missing = part;
                                missing.mId = ESM::RefId::stringRefId(femalePart ? "chargen_missing_head_f" : "chargen_missing_head_m");
                                missing.mModel = "chargen_missing_appearance.nif";
                                out.startRecord(ESM::BodyPart::sRecordId, 0); missing.save(out); out.endRecord(ESM::BodyPart::sRecordId);
                                break;
                            }
                auto female = npc; female.mId = ESM::RefId::stringRefId("npc_hit_female"); female.mScript = {}; female.setIsMale(false);
                auto beast = npc; beast.mId = ESM::RefId::stringRefId("npc_hit_beast"); beast.mScript = {};
                if (boundEquipment || aiDisposition || effectFamily == "ai-creature")
                {
                    female.mSpells.mList = beast.mSpells.mList = aiPlayerSpells;
                    female.mInventory.mList = beast.mInventory.mList = observerAppearance.mInventory.mList;
                    if (aiDisposition)
                        female.mInventory.mList.push_back({1, ESM::RefId::stringRefId("iron shortsword")});
                }
                beast.mRace = ESM::RefId::stringRefId("argonian"); beast.setIsMale(true);
                if (spellCompleteness)
                {
                    auto race = *base.store().get<ESM::Race>().find(female.mRace);
                    race.mId = ESM::RefId::stringRefId("completeness_race");
                    if (characterCreation) race.mData.mFlags &= ~ESM::Race::Playable;
                    ESM::Spell ability; ability.blank(); ability.mId = ESM::RefId::stringRefId("completeness_racial_ability");
                    ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({{ESM::MagicEffect::FireDamage, {}, {}, ESM::RT_Touch, 0, 1, 10, 10},
                        {ESM::MagicEffect::ResistFire, {}, {}, ESM::RT_Self, 0, 0, 17, 17}});
                    race.mPowers.mList = {ESM::RefId::stringRefId("travel_power"), ability.mId};
                    female.mRace = race.mId;
                    std::erase(female.mSpells.mList, ESM::RefId::stringRefId("travel_power"));
                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                    out.startRecord(ESM::Race::sRecordId, 0); race.save(out); out.endRecord(ESM::Race::sRecordId);
                }
                if (npcRanged || encounterProfile.ends_with("-release") || encounterProfile.ends_with("-flight"))
                {
                    const int type = (npcRanged && encounterProfile.ends_with("crossbow"))
                        || encounterProfile.starts_with("crossbow-") ? ESM::Weapon::MarksmanCrossbow
                        : (npcRanged && encounterProfile.ends_with("thrown"))
                            || encounterProfile.starts_with("thrown-") ? ESM::Weapon::MarksmanThrown : ESM::Weapon::MarksmanBow;
                    const auto plain = [&](int type) {
                        for (bool preferTr : {true, false})
                        {
                            if (preferTr && encounterProfile.find("combined") == std::string_view::npos) continue;
                            for (const auto& record : base.store().get<ESM::Weapon>())
                                if (record.mData.mType == type && record.mScript.empty() && record.mEnchant.empty()
                                    && (!preferTr || (record.mId.is<ESM::StringRefId>() && record.mId.getRefIdString().starts_with("T_"))))
                                    return record.mId;
                        }
                        throw std::runtime_error("Plain ranged fixture unavailable");
                    };
                    auto weapon = encounterProfile.starts_with("bow-") ? ESM::RefId::stringRefId("long bow") : plain(type);
                    if (enchantedProjectile && type == ESM::Weapon::MarksmanThrown) weapon = projectileWeapon.mId;
                    if (encounterProfile == "bow-aim-flight")
                    {
                        auto enchanted = *base.store().get<ESM::Weapon>().find(weapon);
                        enchanted.mId = ESM::RefId::stringRefId("aim_enchanted_bow");
                        enchanted.mEnchant = rangedEnchantment.mId;
                        out.startRecord(ESM::Weapon::sRecordId, 0);
                        enchanted.save(out); out.endRecord(ESM::Weapon::sRecordId);
                        weapon = enchanted.mId;
                    }
                    if (encounterProfile.find("combined") != std::string_view::npos)
                        std::cout << "combined ranged=" << weapon << " melee=iron longsword\n";
                    for (auto* participant : {&female, &beast})
                    {
                        const int ammunitionCount = recoverableProjectile ? 1
                            : npcRanged || encounterProfile.find("recycling") != std::string::npos ? 20 : 2;
                        participant->mInventory.mList = {{type == ESM::Weapon::MarksmanThrown ? ammunitionCount : 1, weapon}};
                        if (type != ESM::Weapon::MarksmanThrown)
                            participant->mInventory.mList.push_back({ammunitionCount,
                                enchantedProjectile ? projectileWeapon.mId
                                    : encounterProfile.starts_with("bow-") ? ESM::RefId::stringRefId("iron arrow")
                                    : plain(MWMechanics::getWeaponType(type)->mAmmoType)});
                        participant->mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::Marksman)]
                            = npcRanged || encounterProfile.ends_with("-flight") ? 255 : 100;
                    }
                }
                if (projectileNeighbors)
                    for (auto* participant : {&female, &beast})
                    {
                        participant->mNpdt.mHealth = participant->mNpdt.mMana
                            = participant->mNpdt.mFatigue = 1000;
                        participant->mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Agility)] = 255;
                    }
                if (boundEquipment)
                {
                    female.mNpdt.mHealth = beast.mNpdt.mHealth = summons && !playerLives ? 30000 : 100;
                    ESM::Spell ability; ability.blank(); ability.mId = ESM::RefId::stringRefId("travel_bound_ability");
                    ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({{ESM::MagicEffect::BoundBoots, {}, {}, ESM::RT_Self, 4, 1, 0, 0}});
                    beast.mSpells.mList.push_back(ability.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                }
                if (encounterProfile.find("combined") != std::string_view::npos)
                {
                    beast.mInventory.mList = {{1, ESM::RefId::stringRefId("iron longsword")}};
                    female.mNpdt.mHealth = beast.mNpdt.mHealth = 10000;
                    female.mNpdt.mMana = beast.mNpdt.mMana = 10000;
                    for (bool lethal : {false, true})
                    {
                        ESM::Spell spell; spell.blank();
                        spell.mId = ESM::RefId::stringRefId(lethal ? "combined_kill" : "combined_modifier");
                        spell.mData.mType = ESM::Spell::ST_Spell; spell.mData.mFlags = ESM::Spell::F_Always;
                        spell.mData.mCost = 1;
                        if (lethal) spell.mEffects.populate({{ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Target, 0, 0, 1000, 1000}});
                        else spell.mEffects.populate({
                            {ESM::MagicEffect::Shield, {}, {}, ESM::RT_Self, 0, 2, 20, 20},
                            {ESM::MagicEffect::Sanctuary, {}, {}, ESM::RT_Self, 0, 2, 15, 15},
                            {ESM::MagicEffect::FortifyAttack, {}, {}, ESM::RT_Self, 0, 2, 10, 10},
                            {ESM::MagicEffect::Blind, {}, {}, ESM::RT_Self, 0, 2, 1, 1}});
                        female.mSpells.mList.push_back(spell.mId); beast.mSpells.mList.push_back(spell.mId);
                        out.startRecord(ESM::Spell::sRecordId, 0); spell.save(out); out.endRecord(ESM::Spell::sRecordId);
                    }
                }
                if (effectFamily == "persistent-conditions" || specialConditions)
                    std::erase_if(beast.mSpells.mList, [](auto id) { return id.getRefIdString().starts_with("persistent_"); });
                if (effectFamily == "movement-effects" || neighborPhysics)
                {
                    ESM::Spell ability; ability.blank();
                    ability.mId = ESM::RefId::stringRefId("movement_passive_family");
                    ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({
                        {ESM::MagicEffect::WaterBreathing, {}, {}, ESM::RT_Self, 0, 0, 0, 0},
                        {ESM::MagicEffect::SwiftSwim, {}, {}, ESM::RT_Self, 0, 0, 10, 10},
                        {ESM::MagicEffect::WaterWalking, {}, {}, ESM::RT_Self, 0, 0, 0, 0},
                        {ESM::MagicEffect::Burden, {}, {}, ESM::RT_Self, 0, 0, 10, 10},
                        {ESM::MagicEffect::Feather, {}, {}, ESM::RT_Self, 0, 0, 10, 10},
                        {ESM::MagicEffect::Jump, {}, {}, ESM::RT_Self, 0, 0, 10, 10},
                        {ESM::MagicEffect::Levitate, {}, {}, ESM::RT_Self, 0, 0, 10, 10},
                        {ESM::MagicEffect::SlowFall, {}, {}, ESM::RT_Self, 0, 0, 10, 10}});
                    beast.mSpells.mList.push_back(ability.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out);
                    out.endRecord(ESM::Spell::sRecordId);
                    if (deepMovement && !wetMovement)
                        for (const auto [id, body] : {
                                std::pair{"movement_disable_levitation", "DisableLevitation\n"},
                                {"movement_enable_levitation", "EnableLevitation\n"},
                                {"movement_invalid_rule", "ModHealth 10\n"}})
                        {
                            ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId(id);
                            script.mScriptText = "Begin " + std::string(id) + "\n" + body + "End " + id + "\n";
                            out.startRecord(ESM::Script::sRecordId, 0); script.save(out);
                            out.endRecord(ESM::Script::sRecordId);
                        }
                }
                if (mixedPassives)
                {
                    const std::vector<ESM::ENAMstruct> family = passiveSelf ? std::vector<ESM::ENAMstruct>{
                        {ESM::MagicEffect::AbsorbHealth, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::AbsorbMagicka, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::AbsorbFatigue, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::AbsorbAttribute, {}, ESM::Attribute::Willpower, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::AbsorbSkill, ESM::Skill::ShortBlade, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::Lock, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::Open, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::Vampirism, {}, {}, ESM::RT_Self, 7, 9, 0, 0}}
                        : statPassives ? std::vector<ESM::ENAMstruct>{
                        {ESM::MagicEffect::DamageAttribute, {}, ESM::Attribute::Willpower, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::RestoreAttribute, {}, ESM::Attribute::Willpower, ESM::RT_Self, 7, 9, 1, 1},
                        {ESM::MagicEffect::DamageSkill, ESM::Skill::ShortBlade, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::RestoreSkill, ESM::Skill::ShortBlade, {}, ESM::RT_Self, 7, 9, 1, 1},
                        {ESM::MagicEffect::DrainHealth, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                        {ESM::MagicEffect::DrainMagicka, {}, {}, ESM::RT_Self, 7, 9, 4, 4},
                        {ESM::MagicEffect::DrainFatigue, {}, {}, ESM::RT_Self, 7, 9, 5, 5},
                        {ESM::MagicEffect::StuntedMagicka, {}, {}, ESM::RT_Self, 7, 9, 0, 0}}
                        : std::vector<ESM::ENAMstruct>{
                        {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 7, 9, 10, 20},
                        {ESM::MagicEffect::FortifySkill, ESM::Skill::Acrobatics, {}, ESM::RT_Self, 7, 9, 5, 10},
                        {ESM::MagicEffect::Jump, {}, {}, ESM::RT_Self, 7, 9, 10, 20},
                        {ESM::MagicEffect::SlowFall, {}, {}, ESM::RT_Self, 7, 9, 25, 30},
                        {ESM::MagicEffect::RallyHumanoid, {}, {}, ESM::RT_Self, 7, 9, 30, 40},
                        {ESM::MagicEffect::BoundDagger, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                        {ESM::MagicEffect::SummonScamp, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                        {ESM::MagicEffect::Invisibility, {}, {}, ESM::RT_Self, 7, 9, 0, 0}};
                    ESM::Spell ability; ability.blank(); ability.mId = ESM::RefId::stringRefId("mixed_passive_ability");
                    ability.mData.mType = ESM::Spell::ST_Ability; ability.mEffects.populate(family);

                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                    ESM::Enchantment constant; constant.blank(); constant.mId = ESM::RefId::stringRefId("mixed_passive_constant");
                    constant.mData.mType = ESM::Enchantment::ConstantEffect; constant.mEffects.populate(family);
                    out.startRecord(ESM::Enchantment::sRecordId, 0); constant.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    ESM::Clothing shirt; shirt.blank(); shirt.mId = ESM::RefId::stringRefId("mixed_passive_shirt");
                    shirt.mData.mType = ESM::Clothing::Shirt; shirt.mData.mValue = 100; shirt.mEnchant = constant.mId;
                    out.startRecord(ESM::Clothing::sRecordId, 0); shirt.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    npc.mInventory.mList.push_back({1, shirt.mId});
                    if (passiveSelf)
                    {
                        female.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Willpower)] = 0;
                        female.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Luck)] = 0;
                        female.mInventory.mList.push_back({1, shirt.mId});
                        // Duplicate record instances exercise retained rolls and replacement identity.
                        female.mInventory.mList.push_back({1, shirt.mId});
                        for (const auto type : {ESM::Spell::ST_Disease, ESM::Spell::ST_Blight, ESM::Spell::ST_Curse})
                        {
                            ESM::Spell condition; condition.blank(); condition.mData.mType = type;
                            condition.mId = ESM::RefId::stringRefId("passive_condition_" + std::to_string(type));
                            condition.mEffects.populate({{ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Willpower,
                                ESM::RT_Self, 0, 0, 1, 1}});
                            out.startRecord(ESM::Spell::sRecordId, 0); condition.save(out); out.endRecord(ESM::Spell::sRecordId);
                            female.mSpells.mList.push_back(condition.mId); npc.mSpells.mList.push_back(condition.mId);
                        }
                        ESM::Spell cures; cures.blank(); cures.mId = ESM::RefId::stringRefId("passive_whole_cures");
                        cures.mData.mType = ESM::Spell::ST_Ability;
                        cures.mEffects.populate({{ESM::MagicEffect::CureCommonDisease, {}, {}, ESM::RT_Self, 0, 0, 0, 0},
                            {ESM::MagicEffect::CureBlightDisease, {}, {}, ESM::RT_Self, 0, 0, 0, 0},
                            {ESM::MagicEffect::RemoveCurse, {}, {}, ESM::RT_Self, 0, 0, 1, 1}});
                        out.startRecord(ESM::Spell::sRecordId, 0); cures.save(out); out.endRecord(ESM::Spell::sRecordId);
                        npc.mSpells.mList.push_back(cures.mId);
                        const auto writeSource = [&](const char* name, int type,
                            const std::vector<ESM::ENAMstruct>& entries, bool authored) {
                            ability.mId = ESM::RefId::stringRefId(std::string(name) + "_ability"); ability.mEffects.populate(entries);
                            out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                            if (authored) npc.mSpells.mList.push_back(ability.mId);
                            constant.mId = ESM::RefId::stringRefId(std::string(name) + "_constant"); constant.mEffects.populate(entries);
                            out.startRecord(ESM::Enchantment::sRecordId, 0); constant.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                            shirt.mId = ESM::RefId::stringRefId(name); shirt.mData.mType = type; shirt.mEnchant = constant.mId;
                            out.startRecord(ESM::Clothing::sRecordId, 0); shirt.save(out); out.endRecord(ESM::Clothing::sRecordId);
                            female.mInventory.mList.push_back({1, shirt.mId});
                        };
                        writeSource("passive_clock_ring", ESM::Clothing::Ring, {
                            {ESM::MagicEffect::Corprus, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Willpower, ESM::RT_Self, 7, 9, 3, 3},
                            {ESM::MagicEffect::FortifyAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 7, 9, 2, 2}}, true);
                        writeSource("passive_cure_amulet", ESM::Clothing::Amulet, {
                            {ESM::MagicEffect::Poison, {}, {}, ESM::RT_Self, 7, 9, 1, 1},
                            {ESM::MagicEffect::CurePoison, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::Paralyze, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::CureParalyzation, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::CureCorprusDisease, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::CureCommonDisease, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::CureBlightDisease, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::RemoveCurse, {}, {}, ESM::RT_Self, 7, 9, 1, 1}}, false);
                        writeSource("passive_resist_ring", ESM::Clothing::Ring, {
                            {ESM::MagicEffect::ResistMagicka, {}, {}, ESM::RT_Self, 7, 9, 100, 100}}, false);
                        writeSource("passive_travel_ring", ESM::Clothing::Ring, {
                            {ESM::MagicEffect::Mark, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::Recall, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::Dispel, {}, {}, ESM::RT_Self, 7, 9, 100, 100},
                            {ESM::MagicEffect::ResistCorprusDisease, {}, {}, ESM::RT_Self, 7, 9, 20, 20},
                            {ESM::MagicEffect::WeaknessToCorprusDisease, {}, {}, ESM::RT_Self, 7, 9, 10, 10},
                            {ESM::MagicEffect::SunDamage, {}, {}, ESM::RT_Self, 7, 9, 2, 2},
                            {ESM::MagicEffect::DivineIntervention, {}, {}, ESM::RT_Self, 7, 9, 0, 0},
                            {ESM::MagicEffect::AlmsiviIntervention, {}, {}, ESM::RT_Self, 7, 9, 0, 0}}, false);
                        // The same ordered source also tests ability activation while dormant
                        // and stock travel no-ops for an NPC recipient.
                        female.mSpells.mList.push_back(ability.mId);
                        npc.mSpells.mList.push_back(ability.mId);
                        ESM::Spell probe; probe.blank(); probe.mId = ESM::RefId::stringRefId("passive_dispel_probe");
                        probe.mData.mType = ESM::Spell::ST_Spell; probe.mData.mFlags = ESM::Spell::F_Always;
                        probe.mEffects.populate({{ESM::MagicEffect::FortifySkill, ESM::Skill::ShortBlade, {}, ESM::RT_Self, 0, 60, 12, 12}});
                        out.startRecord(ESM::Spell::sRecordId, 0); probe.save(out); out.endRecord(ESM::Spell::sRecordId);
                        female.mSpells.mList.push_back(probe.mId);
                    }
                    if (statPassives)
                    {
                        // A player constant exercises manual removal and stock rest;
                        // the NPC also has the matching ability with its own life.
                        female.mInventory.mList.push_back({1, shirt.mId});
                        female.mInventory.mList.push_back({1, ESM::RefId::stringRefId("iron shortsword")});
                        const std::vector<ESM::ENAMstruct> wear{
                            {ESM::MagicEffect::DisintegrateWeapon, {}, {}, ESM::RT_Self, 7, 9, 3, 3},
                            {ESM::MagicEffect::DisintegrateArmor, {}, {}, ESM::RT_Self, 7, 9, 3, 3}};
                        ability.mId = ESM::RefId::stringRefId("passive_wear_ability"); ability.mEffects.populate(wear);
                        out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                        constant.mId = ESM::RefId::stringRefId("passive_wear_constant"); constant.mEffects.populate(wear);
                        out.startRecord(ESM::Enchantment::sRecordId, 0); constant.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                        shirt.mId = ESM::RefId::stringRefId("passive_wear_ring"); shirt.mData.mType = ESM::Clothing::Ring;
                        shirt.mEnchant = constant.mId;
                        out.startRecord(ESM::Clothing::sRecordId, 0); shirt.save(out); out.endRecord(ESM::Clothing::sRecordId);
                        female.mInventory.mList.push_back({1, shirt.mId});
                        female.mSpells.mList.push_back(ability.mId);
                        auto armor = *base.store().get<ESM::Armor>().find(ESM::RefId::stringRefId("iron_cuirass"));
                        armor.mId = ESM::RefId::stringRefId("passive_wear_cuirass"); armor.mScript = {}; armor.mEnchant = {};
                        out.startRecord(ESM::Armor::sRecordId, 0); armor.save(out); out.endRecord(ESM::Armor::sRecordId);
                        female.mInventory.mList.push_back({1, armor.mId});
                    }
                    if (harmfulPassives)
                    {
                        ability.mId = ESM::RefId::stringRefId("harmful_passive_ability");
                        ability.mEffects.populate({
                            {ESM::MagicEffect::DrainAttribute, {}, ESM::Attribute::Strength, ESM::RT_Self, 0, 0, 3, 3},
                            {ESM::MagicEffect::Blind, {}, {}, ESM::RT_Self, 0, 0, 2, 2},
                            {ESM::MagicEffect::Silence, {}, {}, ESM::RT_Self, 0, 0, 0, 0},
                            {ESM::MagicEffect::FireDamage, {}, {}, ESM::RT_Self, 0, 0, 1, 1}});
                        out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                    }
                }
                if (effectFamily == "constant-concealment")
                {
                    ESM::Enchantment enchantment; enchantment.blank();
                    enchantment.mId = ESM::RefId::stringRefId("conceal_constant");
                    enchantment.mData.mType = ESM::Enchantment::ConstantEffect;
                    enchantment.mEffects.populate({{ESM::MagicEffect::Invisibility, {}, {}, ESM::RT_Self, 0, 0, 0, 0}});
                    out.startRecord(ESM::Enchantment::sRecordId, 0); enchantment.save(out);
                    out.endRecord(ESM::Enchantment::sRecordId);
                    ESM::Clothing shirt; shirt.blank(); shirt.mId = ESM::RefId::stringRefId("conceal_constant_shirt");
                    shirt.mData.mType = ESM::Clothing::Shirt; shirt.mEnchant = enchantment.mId;
                    out.startRecord(ESM::Clothing::sRecordId, 0); shirt.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    female.mInventory.mList = {{1, shirt.mId}};
                }
                for (const auto& participant : {female, beast})
                {
                    out.startRecord(ESM::NPC::sRecordId, 0); participant.save(out); out.endRecord(ESM::NPC::sRecordId);
                }
            }
            if (effectFamily == "elemental-shields" || effectFamily == "fortify-resources"
                || effectFamily == "persistent-conditions" || effectFamily == "disintegration"
                || effectFamily == "concealment" || effectFamily == "visibility"
                || effectFamily == "movement-effects" || effectFamily == "player-travel" || neighborPhysics
                || effectFamily == "constant-concealment" || specialConditions)
            {
                // The melee fixture must not select the unrelated lethal spell/item fixtures.
                if (effectFamily == "persistent-conditions")
                    std::erase_if(npc.mSpells.mList, [](auto id) { return !id.getRefIdString().starts_with("persistent_"); });
                else if (specialConditions)
                    std::erase_if(npc.mSpells.mList, [](auto id) {
                        return id.getRefIdString() != "special_corprus" && id.getRefIdString() != "special_vampire";
                    });
                else if (effectFamily == "visibility")
                    std::erase_if(npc.mSpells.mList, [](auto id) {
                        return !id.getRefIdString().starts_with("visibility_");
                    });
                else if (effectFamily == "movement-effects" || neighborPhysics)
                    std::erase_if(npc.mSpells.mList, [](auto id) {
                        return !id.getRefIdString().starts_with("movement_");
                    });
                else if (passiveSelf)
                    std::erase_if(npc.mSpells.mList, [](auto id) { return !id.getRefIdString().starts_with("passive_"); });
                else if (effectFamily == "player-travel")
                    std::erase_if(npc.mSpells.mList, [](auto id) {
                        return !id.getRefIdString().starts_with("travel_");
                    });
                else if (effectFamily != "disintegration") npc.mSpells.mList.clear();
                if (!boundEquipment) npc.mInventory.mList.clear();
                if (objectSoul)
                {
                    npc.mInventory.mList.push_back({3, ESM::RefId::stringRefId("misc_soulgem_petty")});
                    npc.mInventory.mList.push_back({1, ESM::RefId::stringRefId("misc_soulgem_common")});
                }

                if (effectFamily == "concealment")
                    npc.mInventory.mList.push_back({1, ESM::RefId::stringRefId("iron shortsword")});
                if (effectFamily == "disintegration")
                {
                    npc.mInventory.mList.push_back({1, ESM::RefId::stringRefId("iron shortsword")});
                    for (const auto [name, type] : {std::pair{"dis_shield", ESM::Armor::Shield},
                            {"dis_cuirass", ESM::Armor::Cuirass}})
                    {
                        ESM::Armor armor; armor.blank(); armor.mId = ESM::RefId::stringRefId(name);
                        armor.mData.mType = type; armor.mData.mHealth = type == ESM::Armor::Shield ? 20 : 80;
                        armor.mData.mArmor = 60; armor.mData.mWeight = 5;
                        npc.mInventory.mList.push_back({1, armor.mId});
                        out.startRecord(ESM::Armor::sRecordId, 0); armor.save(out); out.endRecord(ESM::Armor::sRecordId);
                    }
                }
                npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::HandToHand)] = 100;
                npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::Destruction)] = 0;
                // Keep the door-magic observer from interrupting live player casts.
                if (effectFamily == "door-magic") npc.mAiData.mFight = 0;
                if (mixedPassives) npc.mSpells.mList.push_back(ESM::RefId::stringRefId("mixed_passive_ability"));
                if (harmfulPassives) npc.mSpells.mList.push_back(ESM::RefId::stringRefId("harmful_passive_ability"));
                if (statPassives || passiveSelf) npc.mNpdt.mAttributes[ESM::Attribute::refIdToIndex(ESM::Attribute::Willpower)] = 40;
                if (jumpConsumers)
                {
                    ESM::Spell ability; ability.blank(); ability.mId = ESM::RefId::stringRefId("movement_jump_passive");
                    ability.mData.mType = ESM::Spell::ST_Ability;
                    ability.mEffects.populate({{ESM::MagicEffect::Jump, {}, {}, ESM::RT_Self, 0, 0, 20, 20}});
                    npc.mSpells.mList.clear(); npc.mSpells.mList.push_back(ability.mId);
                    out.startRecord(ESM::Spell::sRecordId, 0); ability.save(out); out.endRecord(ESM::Spell::sRecordId);
                    npc.mNpdt.mHealth = landingRecovery ? 200 : 20;
                    if (landingRecovery) npc.mNpdt.mSkills[ESM::Skill::refIdToIndex(ESM::Skill::Acrobatics)] = 0;
                }
                out.startRecord(ESM::NPC::sRecordId, 0); npc.save(out); out.endRecord(ESM::NPC::sRecordId);
            }
            if (cellActors)
            {
                ESM::Spell spell; spell.blank(); spell.mId = ESM::RefId::stringRefId("cell_actor_spell");
                spell.mData.mType = ESM::Spell::ST_Spell; spell.mData.mCost = 1;
                spell.mEffects.populate({{ESM::MagicEffect::DamageHealth, {}, {}, ESM::RT_Target, 10, 3, 1, 1}});
                out.startRecord(ESM::Spell::sRecordId, 0); spell.save(out); out.endRecord(ESM::Spell::sRecordId);
                auto caster = npc; caster.mId = ESM::RefId::stringRefId("cell_actor_caster"); caster.mScript = {};
                caster.mAiData.mFight = 100; caster.mAiData.mFlee = 0;
                caster.mInventory.mList.clear(); caster.mSpells.mList = {spell.mId};
                caster.mNpdt.mHealth = 1000; caster.mNpdt.mMana = 1000; caster.mNpdt.mFatigue = 1000;
                for (auto& attribute : caster.mNpdt.mAttributes) attribute = 100;
                for (auto& skill : caster.mNpdt.mSkills) skill = 100;
                out.startRecord(ESM::NPC::sRecordId, 0); caster.save(out); out.endRecord(ESM::NPC::sRecordId);
                auto fighter = caster; fighter.mId = ESM::RefId::stringRefId("cell_actor_fighter");
                fighter.mSpells.mList.clear();
                out.startRecord(ESM::NPC::sRecordId, 0); fighter.save(out); out.endRecord(ESM::NPC::sRecordId);
            }
            if (constantEffects)
                for (size_t i = 0; i < (generalConstants ? 4u : 2u); ++i)
                {
                    out.startRecord(ESM::Enchantment::sRecordId, 0);
                    passiveEnchantments[i].save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    out.startRecord(ESM::Clothing::sRecordId, 0);
                    passiveShirts[i].save(out); out.endRecord(ESM::Clothing::sRecordId);
                }
            for (const auto& armor : defenseArmor)
            {
                out.startRecord(ESM::Armor::sRecordId, 0);
                armor.save(out); out.endRecord(ESM::Armor::sRecordId);
            }
            if (jumpConsumers)
                for (const auto [name, body] : {std::pair{"consumer_force_jump", "ForceJump\n"},
                        {"consumer_force_move_jump", "ForceMoveJump\n"},
                        {"consumer_clear_jump", "ClearForceJump\nClearForceMoveJump\n"}})
                {
                    ESM::Script script; script.blank(); script.mId = ESM::RefId::stringRefId(name);
                    script.mScriptText = "Begin " + std::string(name) + "\n" + body + "End " + name + "\n";
                    out.startRecord(ESM::Script::sRecordId, 0); script.save(out); out.endRecord(ESM::Script::sRecordId);
                }
            if (sneakDetection)
                for (const auto [name, value] : {std::pair{"fSneakSkillMult", 100.f}, {"fSneakDistanceBase", 1.f},
                        {"fSneakDistanceMultiplier", 0.f}})
                {
                    auto setting = *base.store().get<ESM::GameSetting>().find(name); setting.mValue.setFloat(value);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); setting.save(out); out.endRecord(ESM::GameSetting::sRecordId);
                }
            if (jumpConsumers)
                for (const auto [name, value] : {std::pair{"fFallDamageDistanceMin", 1.f}, {"fFallAcroBase", 1.f},
                        {"fFallAcroMult", 0.f}, {"fFallDistanceBase", 50.f}, {"fFallDistanceMult", 0.f}})
                {
                    auto setting = *base.store().get<ESM::GameSetting>().find(name); setting.mValue.setFloat(value);
                    out.startRecord(ESM::GameSetting::sRecordId, 0); setting.save(out); out.endRecord(ESM::GameSetting::sRecordId);
                }
            if (shield)
                for (const auto name : {"iBlockMinChance", "iBlockMaxChance"})
                {
                    ESM::GameSetting setting; setting.mId = ESM::RefId::stringRefId(name);
                    setting.mValue.setType(ESM::VT_Int); setting.mValue.setInteger(100);
                    out.startRecord(ESM::GameSetting::sRecordId, 0);
                    setting.save(out); out.endRecord(ESM::GameSetting::sRecordId);
                }
            if (strike)
            {
                out.startRecord(ESM::Enchantment::sRecordId, 0);
                strikeEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                out.startRecord(ESM::Weapon::sRecordId, 0);
                strikeWeapon.save(out); out.endRecord(ESM::Weapon::sRecordId);
            }
            if (spell)
            {
                out.startRecord(ESM::Spell::sRecordId, 0); restore.save(out); out.endRecord(ESM::Spell::sRecordId);
                out.startRecord(ESM::Spell::sRecordId, 0); ordinaryRestore.save(out); out.endRecord(ESM::Spell::sRecordId);
                out.startRecord(ESM::Spell::sRecordId, 0); mixedRestore.save(out); out.endRecord(ESM::Spell::sRecordId);
                out.startRecord(ESM::Spell::sRecordId, 0); targetRestore.save(out); out.endRecord(ESM::Spell::sRecordId);
                out.startRecord(ESM::Spell::sRecordId, 0); ordinaryTarget.save(out); out.endRecord(ESM::Spell::sRecordId);
                if (timed)
                {
                    out.startRecord(ESM::Spell::sRecordId, 0);
                    timedResistance.save(out); out.endRecord(ESM::Spell::sRecordId);
                    out.startRecord(ESM::Spell::sRecordId, 0);
                    targetResistance.save(out); out.endRecord(ESM::Spell::sRecordId);
                    if (effectLifecycle)
                    {
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        normalResistance.save(out); out.endRecord(ESM::Spell::sRecordId);
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        elementalDamage.save(out); out.endRecord(ESM::Spell::sRecordId);
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        timedRestore.save(out); out.endRecord(ESM::Spell::sRecordId);
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        slowRestore.save(out); out.endRecord(ESM::Spell::sRecordId);
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        wardBeforeDamage.save(out); out.endRecord(ESM::Spell::sRecordId);
                        out.startRecord(ESM::Spell::sRecordId, 0);
                        damageBeforeWard.save(out); out.endRecord(ESM::Spell::sRecordId);
                    }
                }
                if (projectile)
                {
                    out.startRecord(ESM::Spell::sRecordId, 0);
                    targetDamage.save(out); out.endRecord(ESM::Spell::sRecordId);
                }
                out.startRecord(ESM::Enchantment::sRecordId, 0);
                rangedEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                if (projectile)
                {
                    out.startRecord(ESM::Enchantment::sRecordId, 0);
                    usedEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                    out.startRecord(ESM::Clothing::sRecordId, 0);
                    usedItem.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    if (effectLifecycle)
                    {
                        out.startRecord(ESM::Enchantment::sRecordId, 0);
                        usedWardEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                        out.startRecord(ESM::Clothing::sRecordId, 0);
                        usedWardItem.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    }
                    if (collection)
                    {
                        out.startRecord(ESM::Enchantment::sRecordId, 0);
                        onceEnchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                        out.startRecord(ESM::Clothing::sRecordId, 0);
                        onceItem.save(out); out.endRecord(ESM::Clothing::sRecordId);
                    }
                }
            }
            if (characterCreation)
            {
                auto placedNpc = npc;
                placedNpc.mId = ESM::RefId::stringRefId("chargen_autocalc_npc"); placedNpc.mScript = {};
                placedNpc.mNpdtType = ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS;
                placedNpc.mFlags |= ESM::NPC::Autocalc;
                placedNpc.mAiData.mFight = 0;
                out.startRecord(ESM::NPC::sRecordId, 0); placedNpc.save(out); out.endRecord(ESM::NPC::sRecordId);
            }
            if (deepMovement)
            {
                auto breath = *base.store().get<ESM::GameSetting>().find("fHoldBreathTime");
                breath.mValue.setFloat(1.f);
                out.startRecord(ESM::GameSetting::sRecordId, 0); breath.save(out); out.endRecord(ESM::GameSetting::sRecordId);
            }
            ESM::Static floor; floor.blank(); floor.mId = ESM::RefId::stringRefId("npc_door_floor");
            floor.mModel = "placement-floor.osgt";
            out.startRecord(ESM::Static::sRecordId, 0); floor.save(out); out.endRecord(ESM::Static::sRecordId);
            ESM::Door door; door.blank(); door.mId = ESM::RefId::stringRefId("npc_door"); door.mModel = "npc-door.osgt";
            out.startRecord(ESM::Door::sRecordId, 0); door.save(out); out.endRecord(ESM::Door::sRecordId);
            if (effectFamily == "door-magic" || boundEquipment)
            {
                ESM::Container chest = *base.store().get<ESM::Container>().begin();
                chest.mId = ESM::RefId::stringRefId("npc_spell_container");
                chest.mScript = {};
                chest.mModel = "placement-container.osgt";
                chest.mFlags = ESM::Container::Unknown; chest.mWeight = 1000;
                chest.mInventory.mList = {{1, ESM::RefId::stringRefId("iron longsword")}};
                out.startRecord(ESM::Container::sRecordId, 0); chest.save(out); out.endRecord(ESM::Container::sRecordId);
            }
            if (effectFamily == "visibility")
            {
                ESM::Miscellaneous key = *base.store().get<ESM::Miscellaneous>().begin();
                key.mId = ESM::RefId::stringRefId("visibility_key"); key.mScript = {};
                key.mData.mFlags |= ESM::Miscellaneous::Key;
                out.startRecord(ESM::Miscellaneous::sRecordId, 0); key.save(out); out.endRecord(ESM::Miscellaneous::sRecordId);
                ESM::Enchantment enchantment; enchantment.blank();
                enchantment.mId = ESM::RefId::stringRefId("visibility_object_enchantment");
                enchantment.mData.mType = ESM::Enchantment::ConstantEffect;
                enchantment.mEffects.populate({{ESM::MagicEffect::Light, {}, {}, ESM::RT_Self, 0, 0, 1, 1}});
                out.startRecord(ESM::Enchantment::sRecordId, 0); enchantment.save(out); out.endRecord(ESM::Enchantment::sRecordId);
                ESM::Clothing clothing = *base.store().get<ESM::Clothing>().find(ESM::RefId::stringRefId("common_shirt_01"));
                clothing.mId = ESM::RefId::stringRefId("visibility_enchanted_object"); clothing.mScript = {};
                clothing.mEnchant = enchantment.mId;
                out.startRecord(ESM::Clothing::sRecordId, 0); clothing.save(out); out.endRecord(ESM::Clothing::sRecordId);
                ESM::Creature creature = *base.store().get<ESM::Creature>().find(ESM::RefId::stringRefId("dremora"));
                creature.mId = ESM::RefId::stringRefId("visibility_creature"); creature.mScript = {};
                out.startRecord(ESM::Creature::sRecordId, 0); creature.save(out); out.endRecord(ESM::Creature::sRecordId);
            }
            ESM::Container earlierOwner; earlierOwner.blank();
            earlierOwner.mId = ESM::RefId::stringRefId("npc_magic_earlier_inventory");
            if (effectLifecycle && strike)
            {
                out.startRecord(ESM::Container::sRecordId, 0);
                earlierOwner.save(out); out.endRecord(ESM::Container::sRecordId);
            }
            ESM::Cell cell; cell.blank(); cell.mName = "NPC Door Contact Test";
            if (!encounterProfile.empty() || effectFamily == "movement-effects" || effectFamily == "door-magic")
                cell.mAmbi.mAmbient = cell.mAmbi.mSunlight
                    = encounterProfile.starts_with("vanilla-multi-") ? 0x00181818 : 0x00b0b0b0;
            cell.mData.mFlags = ESM::Cell::Interior | (specialConditions ? ESM::Cell::QuasiEx : 0);
            if (wetMovement)
            {
                cell.mData.mFlags |= ESM::Cell::HasWater;
                cell.mWater = deepMovement ? 1000.f : 150.f;
                cell.mHasWaterHeightSub = true;
            }
            if (specialConditions) cell.mRegion = base.store().get<ESM::Region>().begin()->mId;
            cell.updateId();
            out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
            uint32_t index = 0;
            if (effectLifecycle && strike)
            {
                // Inventory owner 2 is a container; NPC combat slot 2 must map to owner 3.
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0};
                placed.mRefID = earlierOwner.mId; placed.mPos = {{-200, -200, 1}, {0, 0, 0}};
                placed.save(out);
            }
            for (auto record : {placedActor, floor.mId, door.mId})
            {
                if (storyEncounter && record == door.mId) continue;
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                // Leave the door clear for the two-desktop Touch capture.
                if (record == placedActor) placed.mPos = worldCollision
                    ? ESM::Position{{60, -70, 1}, {0, 0, 0}}
                    : effectFamily == "door-magic" && !objectSpells
                    ? ESM::Position{{1000, 1000, 1}, {0, 0, 0}}
                    : ESM::Position{{60, -32, 1}, {0, 0, 0}};
                placed.save(out);
            }
            if (effectFamily == "player-travel")
            {
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0};
                if (objectTravel)
                {
                    placed.mRefID = ESM::RefId::stringRefId("divinemarker");
                    placed.mPos = {{-100, -120, 1}, {0, 0, 0}}; placed.save(out);
                    placed.mRefNum = {++index, 0};
                }
                placed.mRefID = door.mId; placed.mPos = {{60, -300, 0}, {0, 0, 0}};
                placed.mTeleport = true; placed.mDestCell = "NPC Door Recall Test";
                placed.mDoorDest = {{60, -250, 1}, {0, 0, 0}};
                placed.save(out);
            }
            if (effectFamily == "door-magic" || boundEquipment)
            {
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0};
                placed.mRefID = ESM::RefId::stringRefId("npc_spell_container");
                placed.mPos = boundEquipment ? ESM::Position{{60, -350, 1}, {0, 0, 0}}
                    : ESM::Position{{30, -100, 1}, {0, 0, 0}};
                placed.save(out);
            }
            if (socialLifecycle)
            {
                ESM::CellRef witness; witness.blank();
                witness.mRefNum = {++index, 0};
                witness.mRefID = ESM::RefId::stringRefId("npc_witness_alarm");
                witness.mPos = {{npcRanged ? 175.f : 100.f, -120, 1}, {0, 0, 0}};
                witness.save(out);
                if (neighborCombat)
                {
                    witness.mRefNum = {++index, 0};
                    witness.mPos = {{npcRanged ? 250.f : 175.f, -120, 1}, {0, 0, 0}};
                    witness.save(out);
                    if (effectFamily == "neighbor-expanded" || manyNeighbors
                        || (effectFamily == "movement-effects" && deepMovement && !wetMovement))
                    {
                        witness.mRefNum = {++index, 0};
                        witness.mPos = {{250, -120, 1}, {0, 0, 0}};
                        witness.save(out);
                        if (manyNeighbors)
                        {
                            witness.mRefNum = {++index, 0};
                            if (neighborCreature) witness.mRefID = ESM::RefId::stringRefId("neighbor_test_creature");
                            witness.mPos = {{325, -120, 1}, {0, 0, 0}};
                            witness.save(out);
                        }
                    }
                }
            }
            if (effectFamily == "visibility")
                for (const auto [record, x, y] : {
                        std::tuple{ESM::RefId::stringRefId("visibility_key"), 130.f, -80.f},
                        {ESM::RefId::stringRefId("visibility_enchanted_object"), 170.f, -80.f},
                        {ESM::RefId::stringRefId("visibility_creature"), 210.f, -80.f}})
                {
                    ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                    placed.mPos = {{x, y, 1}, {0, 0, 0}}; placed.save(out);
                }
            if (characterCreation && !storyEncounter)
            {
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0};
                placed.mRefID = ESM::RefId::stringRefId("chargen_autocalc_npc");
                placed.mPos = {{-200, -400, 1}, {0, 0, 0}}; placed.save(out);
            }
            out.endRecord(ESM::Cell::sRecordId);
            if (aiDisposition || storyWander)
            {
                ESM::Pathgrid grid; grid.blank(); grid.mCell = cell.mId;
                grid.mPoints = {{60, -32, 1}, {60, 200, 1}, {60, 300, 1}};
                // Keep the scoped wander nodes on the fixture's open floor.
                if (storyWander) grid.mPoints = {{60, -32, 1}, {260, -32, 1}, {160, -180, 1}};
                grid.mPoints[0].mConnectionNum = 2;
                grid.mPoints[1].mConnectionNum = 1;
                grid.mPoints[2].mConnectionNum = 1;
                grid.mEdges = {{0, 1}, {1, 0}, {0, 2}, {2, 0}};
                grid.mData.mPoints = uint16_t(grid.mPoints.size());
                out.startRecord(ESM::Pathgrid::sRecordId, 0); grid.save(out);
                out.endRecord(ESM::Pathgrid::sRecordId);
            }
            cell.mName = "NPC Door Path Test"; cell.updateId();
            out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
            for (auto record : {placedActor, floor.mId, door.mId})
            {
                ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                if (record == placedActor) placed.mPos = {{0, -220, 1}, {0, 0, 0}};
                placed.save(out);
            }
            out.endRecord(ESM::Cell::sRecordId);
            if (effectFamily == "player-travel")
            {
                cell.mName = "NPC Door Recall Test"; cell.updateId();
                out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
                const auto destinationActor = ESM::RefId::stringRefId("cell_actor_caster");
                const auto destinationFighter = ESM::RefId::stringRefId("cell_actor_fighter");
                for (auto record : (cellActors ? std::vector{floor.mId, door.mId, destinationActor, destinationFighter} : std::vector{floor.mId, door.mId}))
                {
                    ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                    if (cellActors && record == destinationActor) placed.mPos = {{60, -32, 1}, {0, 0, 0}};
                    if (cellActors && record == destinationFighter) placed.mPos = {{-60, -100, 1}, {0, 0, 0}};
                    placed.save(out);
                }
                if (objectTravel)
                {
                    ESM::CellRef marker; marker.blank(); marker.mRefNum = {++index, 0};
                    marker.mRefID = ESM::RefId::stringRefId("templemarker");
                    marker.mPos = {{100, -100, 1}, {0, 0, 0}}; marker.save(out);
                }
                out.endRecord(ESM::Cell::sRecordId);
            }
            if (cellActors)
            {
                cell.mName = "NPC Empty Interior Test"; cell.updateId();
                out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
                for (const auto record : {floor.mId, door.mId})
                {
                    ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                    placed.save(out);
                }
                if (npcBanks)
                {
                    ESM::CellRef barrel; barrel.blank(); barrel.mRefNum = {++index, 0};
                    acquisitionBarrelIndex = index;
                    barrel.mRefID = ESM::RefId::stringRefId("acquisition_x73");
                    barrel.mPos = {{0, -220, 1}, {0, 0, 0}}; barrel.save(out);
                    for (const auto& [npcId, x, y] : std::vector<std::tuple<const char*, float, float>>{
                        {"fargoth", 60.f, -32.f}, {"vodunius nuccius", -60.f, -100.f}})
                    {
                        ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0};
                        placed.mRefID = ESM::RefId::stringRefId(npcId);
                        placed.mPos = {{x, y, 1}, {0, 0, 0}};
                        placed.save(out);
                    }
                }
                out.endRecord(ESM::Cell::sRecordId);
                if (npcBanks)
                {
                    cell.mName = "NPCDoorRecallMulti"; cell.updateId();
                    out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
                    for (const auto record : {floor.mId, door.mId, ESM::RefId::stringRefId("TR_m1_T_Eldale")})
                    {
                        ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = record;
                        if (record == ESM::RefId::stringRefId("TR_m1_T_Eldale")) placed.mPos = {{60, -32, 1}, {0, 0, 0}};
                        placed.save(out);
                    }
                    out.endRecord(ESM::Cell::sRecordId);
                }
            }
            if (objectTravel)
            {
                auto marker = *base.store().get<ESM::Static>().find(ESM::RefId::stringRefId("divinemarker"));
                marker.mId = ESM::RefId::stringRefId("family_test_marker");
                out.startRecord(ESM::Static::sRecordId, 0); marker.save(out); out.endRecord(ESM::Static::sRecordId);
                for (const auto [x, y] : {std::pair{79, 79}, std::pair{81, 80}})
                {
                    ESM::Cell exterior; exterior.blank(); exterior.mData.mFlags = 0;
                    exterior.mData.mX = x; exterior.mData.mY = y; exterior.updateId();
                    out.startRecord(ESM::Cell::sRecordId, 0); exterior.save(out);
                    ESM::CellRef placed; placed.blank(); placed.mRefNum = {++index, 0}; placed.mRefID = marker.mId;
                    placed.mPos = {{float(x * 8192 + 10), float(y * 8192 + 10), 1}, {0, 0, 0}}; placed.save(out);
                    out.endRecord(ESM::Cell::sRecordId);
                }
            }
            out.close();
            std::ofstream cfg(scratch / "openmw" / "openmw.cfg", std::ios::app);
            cfg << "\ndata=" << std::quoted(scratch.generic_string()) << "\ncontent=NpcDoors.esp\n";
        }
        if (!encounterProfile.empty() && !npcRanged
            && !(encounterProfile.ends_with("-release") || encounterProfile.ends_with("-flight"))) return;
        if (!wetMovement)
        {
            const auto directory = (scratch / "openmw").string();
            const char* arguments[]{"npc-door-path", "--config", directory.c_str()};
            Loadout loadout(readLoadoutOptions(3, arguments));
            if (objectTravel)
            {
                MWClass::registerClasses();
                MWWorld::WorldModel model(loadout.store(), loadout.readers(), 1);
                const auto id = ESM::RefId::stringRefId("family_test_marker");
                const auto sw = MWWorld::closestExteriorMarker(model, {80 * 8192.f + 10, 80 * 8192.f + 10, 1}, id);
                const auto east = MWWorld::closestExteriorMarker(model, {81 * 8192.f + 10, 80 * 8192.f + 10, 1}, id);
                require(!sw.isEmpty() && !east.isEmpty()
                    && sw.getRefData().getPosition().pos[0] == 79 * 8192.f + 10
                    && east.getRefData().getPosition().pos[0] == 81 * 8192.f + 10,
                    "Explicit exterior contexts did not preserve stock SW-first grid selection");
                require(MWWorld::closestInterventionMarker(model, ESM::RefId::stringRefId("NPC Door Contact Test"),
                        {}, id, 256).isEmpty(), "Isolated interior invented an intervention destination");
                if (genericTargets)
                {
                    const auto discovered = loadout.playerAreas(ESM::RefId::esm3ExteriorCell(80, 80), 0, 256, true);
                    const auto selected = MWWorld::closestInterventionMarker(model, ESM::RefId::esm3ExteriorCell(80, 80),
                        {80*8192.f, 80*8192.f, 0}, ESM::RefId::stringRefId("divinemarker"), 256);
                    require(!selected.isEmpty() && std::ranges::find(discovered, selected.getCell()->getCell()->getId()) != discovered.end(),
                        "Discovery omitted an intervention destination outside the initial area");
                    bool bounded = false;
                    try { (void)loadout.playerAreas(ESM::RefId::esm3ExteriorCell(80, 80), 0, 1, true); }
                    catch (const std::invalid_argument&) { bounded = true; }
                    require(bounded, "Intervention destination discovery bypassed the cell budget");
                }
                struct Gem { float capacity; bool empty; };
                const std::array gems{Gem{5, true}, Gem{100, false}, Gem{80, true}, Gem{20, true}, Gem{20, true}};
                const auto select = [&](int value) { return MWMechanics::smallestSoulGem(gems.begin(), gems.end(), value,
                    [](const auto& gem) { return gem.capacity; }, [](const auto& gem) { return gem.empty; }); };
                require(select(10) == gems.begin() + 3 && select(30) == gems.begin() + 2
                    && select(100) == gems.end() && select(0) == gems.end(),
                    "Stock soul-gem selection lost smallest, empty, tie or zero-soul rules");
                require(MWMechanics::activationReach(180, 20, true) == 620
                    && MWMechanics::activationReach(180, 20, false) == 180,
                    "Stock feet conversion or Telekinesis target restriction changed");
                std::cout << "object seams: explicit exterior marker ordering, isolated interior, gem eligibility/ties and reach rules passed\n";
            }
            if (aiDisposition)
            {
                const auto combatRoom = ESM::RefId::stringRefId("NPC Door Contact Test");
                const auto combatActor = loadout.placedActors(combatRoom).at(0);
                InteriorActorScene gridded(loadout, "NPC Door Contact Test", combatActor.mIdentity,
                    "meshes/base_anim.nif", "meshes/base_animkna.nif");
                require(gridded.fleePathgridDestinations().size() == 2,
                    "Connected flee pathgrid candidates missing from content");
                const auto* target = loadout.store().get<ESM::NPC>().find(
                    ESM::RefId::stringRefId("npc_hit_female"));
                const float actorBound = gridded.selectedActorHalfExtentY();
                const float targetBound = gridded.npcHalfExtentY(target->mRace, 1.f);
                const float reach = loadout.store().get<ESM::GameSetting>()
                    .find("fCombatDistance")->mValue.getFloat();
                require(MWMechanics::fleeWithinAttackDistance(true, reach,
                        reach + actorBound + targetBound, actorBound, targetBound)
                    && !MWMechanics::fleeWithinAttackDistance(true, reach,
                        reach + actorBound + targetBound + 1.f, actorBound, targetBound)
                    && !MWMechanics::fleeWithinAttackDistance(false, reach,
                        reach, actorBound, targetBound)
                    && MWMechanics::fleeWithinAttackDistance(true, 1000.f,
                        2000.f, actorBound, targetBound),
                    "Stock Flee near/far, actor bounds, LOS or long-range trigger diverged");
                const auto room = ESM::RefId::stringRefId("NPC Door Path Test");
                const auto actor = loadout.placedActors(room).at(0);
                InteriorActorScene blind(loadout, "NPC Door Path Test", actor.mIdentity,
                    "meshes/base_anim.nif", "meshes/base_animkna.nif");
                blind.enableNavigation(settings.string());
                require(blind.fleePathgridDestinations().empty(),
                    "Pathgrid-free room did not select stock blind flee");
                ActorMovement run; run.enabled = true; run.walkSpeed = 120.f;
                const auto initial = blind.snapshot();
                const auto image = blind.image();
                auto prepared = blind.prepareBlindRun(run, {}, {0, -400, 1});
                require(blind.image() == image && prepared->snapshot().mPosition[1] > initial.mPosition[1],
                    "Prepared blind flee mutated the scene or failed to run away");
                const auto expected = prepared->snapshot();
                blind.install(*prepared);
                require(blind.snapshot().mPosition == expected.mPosition,
                    "Blind flee install diverged from its prepared physics frame");
                if (neighborAi)
                {
                    const auto witness = loadout.placedActors(combatRoom).at(1);
                    if (projectileNeighbors)
                    {
                        const auto placements = loadout.placedActors(combatRoom);
                        std::vector<uint64_t> neighbors;
                        for (size_t i = 1; i < (manyNeighbors ? 5u
                                : effectFamily == "neighbor-expanded" ? 4u : 3u); ++i)
                            neighbors.push_back(placements.at(i).mIdentity);
                        InteriorActorScene hulls(loadout, std::array{combatRoom}, combatActor.mIdentity,
                            "meshes/base_anim.nif", "meshes/base_animkna.nif", neighbors);
                        const auto bodies = hulls.neighborSnapshots();
                        require(bodies.size() == neighbors.size(), "Projectile hull fixture lost a bound NPC");
                        for (const auto& body : bodies)
                        {
                            const std::array<float, 3> start{body.mPosition[0], body.mPosition[1] - 60.f,
                                body.mPosition[2] + 80.f};
                            auto end = start; end[1] += 120.f;
                            const auto hit = hulls.projectileContact(start, end);
                            require(hit && hit->actor == body.mActor,
                                "Server projectile sweep missed or misidentified an NPC hull");
                        }
                        const auto first = bodies.front().mPosition;
                        const std::array<float, 3> crossedFrom{first[0] - 40.f, first[1], first[2] + 80.f};
                        const std::array<float, 3> crossedTo{first[0] + 150.f, first[1], first[2] + 80.f};
                        const auto crossed = hulls.projectileContact(crossedFrom, crossedTo);
                        require(crossed && crossed->actor == bodies.front().mActor,
                            "Projectile crossed the first NPC hull for a farther target");
                        const auto missed = hulls.projectileContact(
                            {first[0] - 40.f, first[1] - 150.f, first[2] + 80.f},
                            {first[0] + 150.f, first[1] - 150.f, first[2] + 80.f});
                        require(!missed || !missed->actor, "Clear projectile corridor produced an NPC contact");
                    }
                    const auto collisionDoor = loadout.ordinaryDoors(combatRoom, 128).at(0).mIdentity;
                    InteriorActorScene shared(loadout, std::array{combatRoom}, combatActor.mIdentity,
                        "meshes/base_anim.nif", "meshes/base_animkna.nif", witness.mIdentity);
                    const std::array doorIds{collisionDoor};
                    shared.bindDoors(doorIds, true);
                    shared.enableNavigation(settings.string());
                    const auto start = shared.snapshot().mPosition;
                    const auto other = shared.neighborSnapshot()->mPosition;
                    shared.travelTo(other, true);
                    const std::array open{ActorSceneDoor{collisionDoor, osg::PIf / 2}};
                    const auto before = shared.image();
                    auto rejected = shared.prepareNavigation(600.f, open);
                    shared.prepareNeighborNavigation(*rejected, 600.f, open, start);
                    require(shared.image() == before, "Prepared shared collision step mutated committed actors");
                    auto repeated = shared.prepareNavigation(600.f, open);
                    shared.prepareNeighborNavigation(*repeated, 600.f, open, start);
                    require(std::ranges::equal(rejected->image(), repeated->image()),
                        "Rejected shared collision step changed the next candidate");
                    shared.install(*repeated);
                    float closest = std::numeric_limits<float>::infinity();
                    for (int tick = 0; tick < 7; ++tick)
                    {
                        auto both = shared.prepareNavigation(600.f, open);
                        shared.prepareNeighborNavigation(*both, 600.f, open, start);
                        shared.install(*both);
                        const auto first = shared.snapshot().mPosition;
                        const auto second = shared.neighborSnapshot()->mPosition;
                        const float dx = first[0] - second[0], dy = first[1] - second[1];
                        closest = std::min(closest, std::sqrt(dx * dx + dy * dy));
                    }
                    require(closest >= 45.f && closest < 90.f,
                        "Converging NPC sweeps did not collide in one staged world");
                    std::cout << "converging shared collision closest=" << closest << '\n';
                }
            }
            const auto cell = ESM::RefId::stringRefId("NPC Door Path Test");
            const auto actor = loadout.placedActors(cell).at(0).mIdentity;
            const auto door = loadout.ordinaryDoors(cell, 128).at(0).mIdentity;
            InteriorActorScene scene(loadout, "NPC Door Path Test", actor, "meshes/base_anim.nif", "meshes/base_animkna.nif");
            const std::array ids{door}; scene.bindDoors(ids, avoidance); scene.enableNavigation(settings.string());
            if (summonProfile == "summons-integrated-resources")
            {
                std::vector<DynamicActorBody> bodies;
                for (const auto& [effect, setting] : MWMechanics::summonSettings())
                {
                    const auto record = MWMechanics::getSummonedCreature(effect, loadout.store());
                    if (record.empty()) continue; // Reserved, unconfigured creature slots.
                    const auto* creature = loadout.store().get<ESM::Creature>().search(record);
                    if (!creature && (effect == ESM::MagicEffect::SummonCreature04 || effect == ESM::MagicEffect::SummonCreature05))
                        continue; // Stock reserved selectors name placeholder records.
                    require(creature, "Configured stock summon creature absent");
                    require(creature->mScript.empty() || !stockActorSpawnDisease(creature->mScript, loadout.store()).empty(), "Stock summon body requires an unsupported script");
                    scene.validateActorAnimations(record);
                    const auto hits = scene.bindHitAnimations(record, true);
                    require(hits.animations.count && hits.knockout.stop && hits.knockdown.stop,
                        "Stock summon hit/body resources incomplete");
                    (void)scene.bindCastAnimations(record);
                    bodies.push_back({DynamicActorOwnership::IdentityTag | (bodies.size() + 1),
                        record, {180.f, -400.f, 31.f}, 0.f});
                    std::cout << "stock resources=" << record << " model=" << creature->mModel
                        << " flags=" << unsigned(creature->mFlags) << '\n';
                }
                require(bodies.size() >= 20, "Stock body resource check requires Morrowind and both expansions");
                std::vector<uint64_t> neighbors;
                for (const auto& body : bodies) neighbors.push_back(body.actor);
                const std::array cells{cell};
                InteriorActorScene combined(loadout, cells, actor, "meshes/base_anim.nif", "meshes/base_animkna.nif", neighbors, bodies);
                require(combined.neighborSnapshots().size() == bodies.size(), "Stock body collision binding incomplete");
                std::cout << "stock summon bodies=" << bodies.size() << " collision/movement/attack/hit/death/cast resources=bound\n";
                return;
            }
            if (participantHits)
            {
                const std::array names{"npc_hit_female", "npc_hit_beast", "npc_door_actor"};
                for (size_t i = 0; i < names.size(); ++i)
                {
                    const auto& npc = *loadout.store().get<ESM::NPC>().find(ESM::RefId::stringRefId(names[i]));
                    expectedHits[i] = scene.bindHitAnimations(npc.mId);
                    require(expectedHits[i].animations.count > 0, "Participant lacks authored hit groups");
                }
                require(expectedHits[0].resourceIdentity.find("xbase_anim_female.kf") != std::string::npos
                    && expectedHits[1].resourceIdentity.find("xbase_animkna.kf") != std::string::npos
                    && expectedHits[1].resourceIdentity.find("xargonian_swimkna.kf") != std::string::npos,
                    "Participant binding lost female or Argonian sources");
            }
            scene.travelTo({0, -40, 1});
            const auto initial = scene.image();
            const std::array closed{ActorSceneDoor{door, 0}}, opened{ActorSceneDoor{door, osg::PIf / 2}};
            for (int tick = 0; tick < 60; ++tick)
            {
                auto step = scene.prepareNavigation(120, closed); scene.install(*step);
            }
            require(scene.snapshot().mPosition[1] > -65, "Closed door obstructed a path south of its geometry");
            auto restored = scene.prepareRestore(initial, opened); scene.install(*restored);
            bool contacted = false;
            for (int tick = 0; tick < 60; ++tick)
            {
                const auto before = scene.image();
                auto step = scene.prepareNavigation(120, opened);
                require(scene.image() == before, "Door collision preparation mutated the NPC frame");
                scene.install(*step);
                const auto snapshot = scene.snapshot();
                contacted |= std::ranges::find(snapshot.mContacts, door) != snapshot.mContacts.end();
            }
            require((avoidance || contacted) && scene.snapshot().mPosition[1] < -120,
                "NPC passed through the committed open door");
            if (avoidance)
            {
                // A rejected candidate must not leave a query using staged
                // geometry, even though the derived navigator cache was warmed.
                auto reset = scene.prepareRestore(initial, closed); scene.install(*reset);
                const auto closedPath = scene.pathTo({0, -40, 1});
                auto rejected = scene.prepareNavigation(120, opened);
                require(scene.pathTo({0, -40, 1}) == closedPath && scene.image() == initial,
                    "Rejected door navigation leaked into committed queries");
                auto rotated = scene.prepareRestore(initial, opened); scene.install(*rotated);
                const auto openPath = scene.pathTo({100, -40, 1});
                auto unrotated = scene.prepareRestore(initial, closed); scene.install(*unrotated);
                require(openPath != scene.pathTo({100, -40, 1}), "Door rotation did not change navigation geometry");
                const std::array moving{ActorSceneDoor{door, 0, true, true}};
                for (int tick = 0; tick < 40; ++tick)
                {
                    auto pending = scene.prepareNavigation(.01f, moving); scene.install(*pending);
                }
                const auto stuck = scene.image();
                require(!std::equal(stuck.end()-8, stuck.end(), initial.end()-8),
                    "Stuck avoidance did not advance its durable random stream");
                auto future = scene.prepareNavigation(.01f, moving);
                auto replay = scene.prepareRestore(stuck, moving); scene.install(*replay);
                auto repeated = scene.prepareNavigation(.01f, moving);
                require(std::ranges::equal(future->image(), repeated->image()), "Avoidance random/timer recovery diverged");
                if (traveler)
                {
                    const std::vector expected(future->image().begin(), future->image().end());
                    future.reset(); repeated.reset(); replay.reset();
                    const auto position = scene.snapshot().mPosition;
                    bool outside = false;
                    try { scene.travelTo({10000000, 10000000, 1}); }
                    catch (const std::invalid_argument&) { outside = true; }
                    require(outside && scene.image() == stuck, "Out-of-range travel discarded the retained destination");
                    scene.unload();
                    require(!scene.loaded() && scene.bodyCount() == 0 && scene.image() == stuck
                        && scene.snapshot().mPosition == position && !scene.arrived(),
                        "Unloading lost the active travel image or retained collision bodies");
                    InteriorActorScene fresh(loadout, "NPC Door Path Test", actor,
                        "meshes/base_anim.nif", "meshes/base_animkna.nif");
                    fresh.bindDoors(ids, true); fresh.enableNavigation(settings.string());
                    fresh.travelTo({20, -40, 1});
                    bool mismatch = false;
                    try { scene.reload(fresh); } catch (const std::invalid_argument&) { mismatch = true; }
                    require(mismatch && !scene.loaded() && scene.image() == stuck,
                        "Mismatched reload changed the dormant destination");
                    fresh.travelTo({0, -40, 1}); scene.reload(fresh);
                    require(scene.loaded() && scene.bodyCount() > 0 && scene.image() == stuck,
                        "Reload did not restore exact travel state");
                    auto next = scene.prepareNavigation(.01f, moving);
                    require(std::ranges::equal(next->image(), expected),
                        "Unload/reload changed the next avoidance, RNG or physics step");
                }
                for (size_t tail : {size_t(8), size_t(16), size_t(48), size_t(56)})
                {
                    auto bad = stuck;
                    std::fill(bad.end()-tail, bad.end()-tail+8, char(-1));
                    bool invalid = false;
                    try { (void)scene.prepareRestore(bad, moving); } catch (const std::invalid_argument&) { invalid = true; }
                    require(invalid && scene.image() == stuck, "Invalid avoidance image changed committed state");
                }
            }
            const auto before = scene.image();
            const std::array invalid{ActorSceneDoor{door, std::numeric_limits<float>::quiet_NaN()}};
            bool rejected = false;
            try { (void)scene.prepareNavigation(120, invalid); } catch (const std::invalid_argument&) { rejected = true; }
            require(rejected && scene.image() == before, "Invalid door angle mutated the NPC scene");
            std::cout << "npc-door collision: same path clear when closed, obstructed when open; invalid angle atomic\n";
        }
        auto crypto = makeProductionCredentialCrypto(); require(bool(crypto), "NPC door crypto unavailable");
        struct Identities final : PlayerIdentityPersistence
        { bool replace(std::span<const PersistedPlayerIdentity>) noexcept override { return true; } } storage;
        CharacterDerivedState derived; derived.attributes.fill(40); derived.skills.fill(10);
        const auto profile = CharacterProfile::restore(CharacterLifecycle::EstablishedCharacter, CharacterCreationPhase::Complete,
            "Door participant", CharacterAppearance{id<RaceRecordId>(1),id<HeadRecordId>(1),id<HairRecordId>(1),CharacterSex::Male},
            CharacterClass{id<ClassRecordId>(1)},id<BirthsignRecordId>(1),derived,{},id<CharacterProfileRevision>(2)).value();
        auto authority = players(SessionGeneration::initial(), 1, 2);
        if (weaponExecution)
        {
            std::vector<CanonicalPlayerEntityState> nearby(authority.players().begin(), authority.players().end());
            for (auto& entity : nearby)
                entity = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(entity, id<ServerTick>(1),
                    Transform(entity.transform().cell(), Position3(60 * 1024, -64 * 1024, 1024),
                        entity.transform().orientation()), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(nearby, authority.activeSessions()));
        }
        if (shield)
        {
            std::vector<CanonicalPlayerEntityState> facing(authority.players().begin(), authority.players().end());
            for (auto& entity : facing)
                entity = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(entity,
                    id<ServerTick>(1), Transform(entity.transform().cell(), entity.transform().position(),
                        Orientation3(Turn32::fromValue(0), Turn32::fromValue(0), Turn32::fromValue(0x80000000u))),
                    LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(facing, authority.activeSessions()));
        }
        std::vector<PersistedPlayerIdentity> records;
        for (uint64_t i : {1, 2})
        {
            CredentialDigest digest; digest.bytes.fill(std::byte(i));
            records.push_back({{id<PlayerId>(i),id<EntityId>(i == 1 ? 111 : 222),id<AppearanceId>(1),testContentManifestId()},
                digest, characterCreation ? std::optional<CanonicalPlayerEntityState>{} : std::optional{*authority.findPlayer(id<PlayerId>(i))},
                characterCreation ? CharacterProfile::fresh() : profile});
        }
        auto registry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
        const auto descriptor = scratch / "native.txt";
        {
            std::ofstream out(descriptor);
            out << "native-runtime-1\nmanifest ";
            for (auto byte : testContentManifestId().bytes()) out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
            out << "\nconfig \"openmw\"\nplayers auto\nactors "
                << (participantHits ? "2 \"npc_hit_female\" \"npc_hit_beast\"" : "\"npc_door_actor\"")
                << "\nloot 1 0\n"
                << "interior \"NPC Door Contact Test\"\ndoors auto\ncell interior:7\n"
                << (effectFamily == "player-travel"
                    ? (cellActors ? "areas 3\ninterior \"NPC Door Recall Test\"\ncell interior:8\ninterior \"NPC Empty Interior Test\"\ncell interior:9\n"
                        : "areas 2\ninterior \"NPC Door Recall Test\"\ncell interior:8\n") : "areas 1\n")
                << (cellActors ? "actors auto " : "npc ");
            if (!cellActors) out << std::quoted(effectFamily == "ai-creature" ? "timeline_creature" : "npc_door_actor") << ' ';
            out << std::quoted(actorSettings.string())
                << (cellActors ? "\n" : worldCollision ? "\ndestination 60 -70 1 120\n" : melee && !movementEffects ? "\ndestination 60 -32 1 120\n"
                    : wetMovement ? "\ndestination 60 -500 1 120\n"
                    : "\ndestination 60 -240 1 120\n");
            if (melee && !cellActors) out << "processing 1 2\nmelee "
                << std::quoted(effectFamily == "ai-creature" ? "handtohand" : "weapononehand") << " \"chop\" 1\n";
            if (lifecycle) out << "respawn " << std::dec << (sourceWaits ? 20 : playerLives ? 20 : boundEquipment ? 90 : 3) << "\n";
            if (characterCreation) out << (sourceWaits
                ? "starting_items 2\n\"common_shirt_01\" 1 8\n\"iron longsword\" 1 16\n"
                : "starting_items 1\n\"common_shirt_01\" 1 8\n");
            if (sharedScript) out << "shared_script \"ambient_pulse_83\" globals 1 \"ambient_counter_83\"\n";
            if (sourceWaits) out << "personal_scripts 2 story 91 scripts 2 script \"ledger_x73\" running 1 script \"relay_q19\" running 1 globals 1 \"ambient_counter_83\" "
                "dialogues 4 \"journey_t37\" \"passage_k61\" \"followup_p82\" \"refusal_x5\" "
                "story 92 scripts 2 script \"ledger_x73\" running 1 script \"relay_q19\" running 1 globals 1 \"ambient_counter_83\" "
                "dialogues 4 \"journey_t37\" \"passage_k61\" \"followup_p82\" \"refusal_x5\"\n";
            else if (personalDialogue) out << "personal_scripts 2 story 91 scripts 2 script \"ledger_x73\" running 0 script \"relay_q19\" running 0 globals 1 \"ambient_counter_83\" "
                "dialogues 4 \"journey_t37\" \"passage_k61\" \"followup_p82\" \"refusal_x5\" "
                "story 92 scripts 2 script \"ledger_x73\" running 0 script \"relay_q19\" running 0 globals 1 \"ambient_counter_83\" "
                "dialogues 4 \"journey_t37\" \"passage_k61\" \"followup_p82\" \"refusal_x5\"\n";
            else if (personalBanks) out << "personal_scripts 2 story 91 scripts 2 script \"ledger_x73\" running 1 script \"relay_q19\" running 0 globals 1 \"ambient_counter_83\" "
                "story 92 scripts 2 script \"ledger_x73\" running 1 script \"relay_q19\" running 0 globals 1 \"ambient_counter_83\"\n";
            else if (personalScript) out << "personal_scripts 2 story 91 script \"ambient_pulse_83\" globals 1 \"ambient_counter_83\" "
                "story 92 script \"ambient_pulse_83\" globals 1 \"ambient_counter_83\"\n";
        }
        if (playerCastLifecycle)
        {
            std::vector<CanonicalPlayerEntityState> placed(authority.players().begin(), authority.players().end());
            for (size_t i = 0; i < placed.size(); ++i)
                placed[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(placed[i], id<ServerTick>(1),
                    Transform(placed[i].transform().cell(), effectFamily == "door-magic"
                        ? Position3((i ? 100 : 0)*1024, -40*1024, 1024)
                        : Position3((i ? (castingInterference ? 100 : -160) : 60)*1024, -400*1024, 1024),
                        placed[i].transform().orientation()), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(placed, authority.activeSessions()));
        }
        if (effectFamily == "persistent-conditions" || effectFamily == "concealment"
            || effectFamily == "constant-concealment"
            || effectFamily == "visibility" || effectFamily == "movement-effects" || neighborPhysics
            || aiDisposition || npcRanged || effectFamily == "ai-creature" || specialConditions)
        {
            std::vector<CanonicalPlayerEntityState> placed(authority.players().begin(), authority.players().end());
            for (size_t i = 0; i < placed.size(); ++i)
                placed[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(placed[i], id<ServerTick>(1),
                    Transform(placed[i].transform().cell(), Position3(
                            (i ? npcRanged ? 20 : -160 : effectFamily == "neighbor-expanded"
                                || manyNeighbors ? 175 : projectileNeighbors ? 100 : 60)*1024,
                            (i ? npcRanged ? -200 : -400 : projectileNeighbors ? -200 : -400)*1024, 1024),
                        placed[i].transform().orientation()), LinearVelocity3(0, 0, 0)));
            authority = std::get<CanonicalServerState>(createCanonicalServerState(placed, authority.activeSessions()));
        }
        if (weaponExecution) return;
        auto manifest = testContentManifest();
        if (effectFamily == "player-travel")
        {
            std::vector spaces{CellSpaceDeclaration{id<CellSpaceId>(7), CellSpaceKind::Interior},
                CellSpaceDeclaration{id<CellSpaceId>(8), CellSpaceKind::Interior}};
            std::vector cells{CellId::interior(id<CellSpaceId>(7)), CellId::interior(id<CellSpaceId>(8))};
            if (cellActors) { spaces.push_back({id<CellSpaceId>(9), CellSpaceKind::Interior}); cells.push_back(CellId::interior(id<CellSpaceId>(9))); }
            manifest = ContentManifest::create(testContentManifestId(), spaces, cells,
                id<AppearanceId>(1), testMovementProfile()).value();
        }
        InventoryHost host(descriptor, manifest, *registry, *crypto, {});
        require(host.environment() != nullptr, "V17 lost the native time/weather owner");
        auto& service = host.service(); service.synchronizeCells(authority);
        if (characterCreation)
        {
            auto& native = dynamic_cast<InventoryService&>(service);
            const auto checkpoint = authority.players().front().transform();
            require(host.characterContent(manifest.id(), checkpoint, checkpoint).has_value(), "Native startup discovery unavailable");
            require(!native.allowsPlayerMovement(id<PlayerId>(1)) && !native.allowsPlayerMovement(id<PlayerId>(2)),
                "Fresh native characters can enter gameplay");
            const auto configArgument = (scratch / "openmw").string();
            const char* arguments[]{"chargen-installer", "--config", configArgument.c_str()};
            Loadout source(readLoadoutOptions(3, arguments));
            require(source.store().get<ESM::NPC>().find(ESM::RefId::stringRefId("chargen_autocalc_npc"))->mNpdtType
                == ESM::NPC::NPC_WITH_AUTOCALCULATED_STATS, "Headless autocalculated NPC fixture absent");
            const auto shirt = ESM::RefId::stringRefId("common_shirt_01");
            const StartingItem starting{id<ItemPrototypeId>(MWWorld::inventoryRecordId(shirt)), 1,
                uint8_t(MWWorld::InventoryStore::Slot_Shirt)};
            std::vector<StartingItem> expectedStarters{starting};
            if (sourceWaits) expectedStarters.push_back({id<ItemPrototypeId>(MWWorld::inventoryRecordId(
                ESM::RefId::stringRefId("iron longsword"))), 1,
                uint8_t(MWWorld::InventoryStore::Slot_CarriedRight)});
            auto catalog = host.characterContent(manifest.id(), checkpoint, checkpoint);
            require(catalog && std::ranges::equal(catalog->startingInventory(), expectedStarters),
                "Configured native starter policy missing from completion catalog");
            std::ifstream descriptorInput(descriptor);
            std::string baseDescriptor((std::istreambuf_iterator<char>(descriptorInput)), std::istreambuf_iterator<char>());
            baseDescriptor.erase(baseDescriptor.find("starting_items"));
            for (const auto& policy : {"starting_items 65\n", "starting_items 1\n\"missing_starter\" 0 -1\n",
                    "starting_items 1\n\"missing_starter\" 1 19\n"})
            {
                const auto invalidDescriptor = scratch / "invalid-starter-native.txt";
                { std::ofstream out(invalidDescriptor); out << baseDescriptor << '\n' << policy; }
                bool rejected = false;
                try { InventoryHost invalid(invalidDescriptor, manifest, *registry, *crypto, {}); }
                catch (const std::invalid_argument&) { rejected = true; }
                require(rejected, "Invalid native starter policy admitted");
            }
            require(bool(catalog), "Native character fixture choices unavailable");
            const CharacterRaceDefinition* race = nullptr;
            for (const auto& value : source.store().get<ESM::Race>())
                if (auto found = value.mId == ESM::RefId::stringRefId("breton")
                    ? catalog->find(id<RaceRecordId>(*characterRecordId(value.mId.getRefIdString()))) : nullptr;
                    found && found->appearances.size() >= 2) { race = found; break; }
            const CharacterClassDefinition* cls = nullptr;
            for (const auto& value : source.store().get<ESM::Class>())
                if (auto found = catalog->find(id<ClassRecordId>(*characterRecordId(value.mId.getRefIdString())))) { cls = found; break; }
            std::optional<BirthsignRecordId> sign;
            for (const auto& value : source.store().get<ESM::BirthSign>())
                if (value.mId == ESM::RefId::stringRefId("Elfborn")) sign = id<BirthsignRecordId>(*characterRecordId(value.mId.getRefIdString()));
            require(race && cls && sign && catalog->find(*sign), "Character selection fixture incomplete");
            std::array<CharacterProfile, 2> completed{CharacterProfile::fresh(), CharacterProfile::fresh()};
            for (size_t index = 0; index < 2; ++index)
            {
                const auto choose = [&](CharacterCreationChoice choice) {
                    const auto kind = choice.index();
                    auto changed = applyCharacterCreation(completed[index], *catalog, {completed[index].revision(), std::move(choice)});
                    if (const auto* error = std::get_if<CharacterProfileError>(&changed))
                        std::cerr << "Native fixture choice " << kind << " failed: " << int(*error) << '\n';
                    require(std::holds_alternative<CharacterProfile>(changed), "Native fixture character choice rejected");
                    completed[index] = std::get<CharacterProfile>(std::move(changed));
                };
                choose(SetCharacterName{index ? "Second native character" : "First native character"});
                const auto missingHead = [](CharacterSex sex) { return id<HeadRecordId>(*characterRecordId(
                    sex == CharacterSex::Female ? "chargen_missing_head_f" : "chargen_missing_head_m")); };
                auto appearance = *std::ranges::find_if(race->appearances, [&](auto value) { return value.head != missingHead(value.sex); });
                if (index) for (auto other : race->appearances)
                    if (other.sex != appearance.sex && other.head != missingHead(other.sex)) { appearance = other; break; }
                choose(SetCharacterAppearance{appearance});
                if (index) choose(SetCharacterClass{CustomClassDefinition{"Scholar", {}, ClassSpecialization::Magic,
                    {0, 1}, {2, 3, 4, 5, 6}, {7, 8, 9, 10, 11}}});
                else if (sourceWaits) choose(SetCharacterClass{CustomClassDefinition{"Fighter", {},
                    ClassSpecialization::Combat, {0, 5}, {0, 1, 2, 3, 4}, {5, 6, 7, 8, 26}}});
                else choose(SetCharacterClass{cls->id});
                choose(SetCharacterBirthsign{*sign}); choose(CompleteCharacterCreation{});
            }
            const auto image = [](const auto& owner) { return std::vector(owner.inventoryImage().begin(), owner.inventoryImage().end()); };
            CanonicalWorldTimeState worldTime; worldTime.daysPassed = 42; worldTime.day = 1; worldTime.year = 427;
            auto world = CanonicalWorldState::initial(worldTime, GlobalVariableCatalog::create({}).value(),
                QuestJournalCatalog::create(testContentManifestId(), {}, {}).value(),
                FactionDialogueCatalog::create(testContentManifestId(), {}, {}).value()).value();
            const auto checkAcquisition = [&] {
                const auto number = [](const auto& runtime, std::string_view name) {
                    for (const auto& [key, value] : runtime.runtime.script.mLocals.mVariables)
                        if (key == name) return value.getFloat();
                    throw std::runtime_error("Acquisition bank local missing");
                };
                auto established = records;
                for (size_t i = 0; i < 2; ++i) {
                    established[i].characterProfile = completed[i]; established[i].savedPlayer = authority.players()[i];
                }
                auto establishedRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                    PlayerIdentityRegistry::create(*crypto, storage, established));
                const auto multiDescriptor = scratch / "native-multi-quest.txt";
                {
                    std::ofstream out(multiDescriptor, std::ios::binary);
                    out << "native-runtime-1\nmanifest ";
                    const auto manifestId = testContentManifestId();
                    for (auto byte : manifestId.bytes())
                        out << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<unsigned>(byte);
                    out << std::dec << "\nconfig \"openmw\"\nplayers auto\nactors \"npc_door_actor\"\nloot 1 0\n"
                        << "interior \"NPC Empty Interior Test\"\ndoors auto\ncell interior:9\n"
                        << "areas 2\ninterior \"NPCDoorRecallMulti\"\ncell interior:8\n"
                        << "actors auto " << std::quoted(actorSettings.string()) << "\nrespawn 20\n"
                        << "starting_items 2\n\"common_shirt_01\" 1 8\n\"iron longsword\" 1 16\n"
                        << "shared_script \"ambient_pulse_83\" globals 1 \"ambient_counter_83\"\n"
                        << "personal_scripts 3 "
                        << "story 951 scripts 2 script \"fargothScript\" running 1 script \"fargoth_helper\" running 1 globals 1 \"ambient_counter_83\" "
                           "dialogues 2 \"MS_FargothRing\" \"fargoth_ring_topic\" "
                        << "story 952 scripts 1 script \"nucciusScript\" running 1 globals 1 \"ambient_counter_83\" "
                           "dialogues 2 \"MS_Nuccius\" \"nuccius_topic\" "
                        << "story 953 scripts 2 script \"TR_m1_T_EldaleSc\" running 1 script \"TR_m0_TelvanniHortDeathSc\" running 0 "
                           "globals 1 \"ambient_counter_83\" dialogues 2 \"TR_M1_GS_MQ_4\" \"puzzling riddles\"\n";
                    out << "acquisitions 1 story 951 container " << ((uint64_t{1} << 63) | (uint64_t{1} << 32) | acquisitionBarrelIndex)
                        << " item \"ring_keley\" count 1\n";
                }
                const auto multiManifest = ContentManifest::create(testContentManifestId(),
                    std::vector{CellSpaceDeclaration{id<CellSpaceId>(7), CellSpaceKind::Interior},
                        CellSpaceDeclaration{id<CellSpaceId>(8), CellSpaceKind::Interior},
                        CellSpaceDeclaration{id<CellSpaceId>(9), CellSpaceKind::Interior}},
                    std::vector{CellId::interior(id<CellSpaceId>(7)), CellId::interior(id<CellSpaceId>(8)), CellId::interior(id<CellSpaceId>(9))},
                    id<AppearanceId>(1), testMovementProfile()).value();
                InventoryHost multiHost(multiDescriptor, multiManifest, *registry, *crypto, {});
                auto& multiService = dynamic_cast<InventoryService&>(multiHost.service());
                const auto& defs = multiService.characterBinding().mPersonalScripts->definitions();
                require(defs.size() == 6
                    && defs[0].encounter && defs[0].encounter->record == ESM::RefId::stringRefId("fargoth")
                    && defs[0].encounter->cell == ESM::RefId::stringRefId("NPC Empty Interior Test")
                    && defs[0].members.size() == 1
                    && defs[0].script->initial().runtime.script.mId == ESM::RefId::stringRefId("fargothScript")
                    && defs[0].members[0].script->initial().runtime.script.mId == ESM::RefId::stringRefId("fargoth_helper")
                    && defs[2].encounter && defs[2].encounter->record == ESM::RefId::stringRefId("vodunius nuccius")
                    && defs[2].encounter->cell == ESM::RefId::stringRefId("NPC Empty Interior Test")
                    && defs[4].encounter && defs[4].encounter->record == ESM::RefId::stringRefId("TR_m1_T_Eldale")
                    && defs[4].encounter->cell == ESM::RefId::stringRefId("NPCDoorRecallMulti")
                    && defs[0].encounter->reference != defs[2].encounter->reference
                    && defs[2].encounter->reference != defs[4].encounter->reference,
                    "Multi-cell scripted-NPC stories did not bind per-story EncounterBinding targets or npc->mScript");
                std::vector<CanonicalPlayerEntityState> multiPlayers(authority.players().begin(), authority.players().end());
                for (size_t i = 0; i < multiPlayers.size(); ++i)
                    multiPlayers[i] = CanonicalPlayerEntityState(multiPlayers[i].playerId(), multiPlayers[i].entityId(),
                        multiPlayers[i].appearanceId(),
                        Transform(CellId::interior(id<CellSpaceId>(9)), Position3(int64_t((i ? -60 : 60) * 1024), -80 * 1024, 1024),
                            multiPlayers[i].transform().orientation()),
                        LinearVelocity3(0, 0, 0), id<EntityRevision>(1), id<AuthorityEpoch>(1), id<ServerTick>(1));
                auto multiAuthority = std::get<CanonicalServerState>(
                    createCanonicalServerState(multiPlayers, authority.activeSessions()));
                multiService.synchronizeCells(multiAuthority);
                for (size_t i = 0; i < 2; ++i)
                {
                    auto complete = multiService.prepareCharacterCompletion(
                        multiAuthority, id<PlayerId>(i + 1), completed[i], id<ServerTick>(1));
                    require(complete && complete->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed,
                        "Multi-cell scripted-NPC character completion failed");
                    multiService.synchronizeCells(multiAuthority);
                }
                auto scheduledStep = multiService.prepareNativePlayerTick(
                    multiAuthority, id<ServerTick>(2), 1.f / 30, {}, &world, {}, {});
                require(scheduledStep
                    && scheduledStep->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed,
                    "Multi-cell scripted-NPC scheduled player tick failed");
                const auto multiSavedBefore = image(multiService);
                const auto multiStories = multiService.characterBinding().mPersonalScripts->restore(
                    readActorCampaign({reinterpret_cast<const char*>(multiSavedBefore.data()), multiSavedBefore.size()}).personalScripts);
                require(multiStories.size() == 6
                    && number(multiStories[0].members[0], "calls") == 1.f
                    && number(multiStories[2].runtime, "calls") == 1.f
                    && number(multiStories[4].runtime, "calls") == 1.f,
                    "Multi-cell scripted-NPC scheduled banks did not advance per-story NPC scripts");
                const auto keleyRing = ESM::RefId::stringRefId("ring_keley");
                const auto source = multiService.characterBinding().mQuestItemSources.front().container;
                const auto view = [&](InventoryService& owner, uint64_t who) {
                    return owner.projectInventory(multiAuthority, id<SessionId>(who), id<ServerTick>(3),
                        id<CanonicalRevision>(3)).value();
                };
                const auto sourceView = [&](InventoryService& owner, uint64_t who) {
                    const auto projected = view(owner, who);
                    const auto found = std::ranges::find(projected.containers, id<ContainerId>(source),
                        &ReliableContainerInventoryBaseline::container);
                    require(found != projected.containers.end(), "Acquisition container was not visible");
                    return *found;
                };
                const auto command = [&](InventoryService& owner, uint64_t who) {
                    const auto projected = view(owner, who);
                    const auto barrel = sourceView(owner, who);
                    const auto found = std::ranges::find(barrel.stacks,
                        id<ItemPrototypeId>(MWWorld::inventoryRecordId(keleyRing)), &CanonicalItemStack::prototypeId);
                    require(found != barrel.stacks.end(), "Acquisition source ring missing");
                    return ClientInventoryTransactionCommand{id<SessionId>(who),
                        multiAuthority.findActiveSession(id<SessionId>(who))->sessionGeneration(),
                        CommandSequence::initial(), id<CommandId>(3), id<CanonicalRevision>(3),
                        InventoryTransactionKind::TakeFromContainer, barrel.container, found->prototypeId,
                        found->stackId, 1, {}, projected.playerInventory.front().revision, barrel.revision, {},
                        multiAuthority.findPlayer(id<PlayerId>(who))->transform().position()};
                };
                const auto intent = [&](InventoryService& owner, const ClientInventoryTransactionCommand& request) {
                    return owner.prepareInventory(multiAuthority, bind(multiAuthority, request).proposal());
                };
                const auto pickup = [&](InventoryService& owner, uint64_t who, uint64_t tick) {
                    auto pending = intent(owner, command(owner, who));
                    require(bool(pending), "Authenticated quest acquisition intent rejected");
                    return owner.prepareNativePlayerTick(multiAuthority, id<ServerTick>(tick), 1.f / 30,
                        std::move(pending), &world, {}, {});
                };
                const auto held = [&](InventoryService& owner, uint64_t who) {
                    int count = 0;
                    const auto projected = view(owner, who);
                    for (const auto& stack : projected.playerInventory.front().stacks)
                        if (stack.prototypeId == id<ItemPrototypeId>(MWWorld::inventoryRecordId(keleyRing)))
                            count += stack.count;
                    return count;
                };
                const auto originalBarrel = sourceView(multiService, 1).stacks;
                const auto beforePickup = image(multiService);
                auto request = command(multiService, 1);
                for (unsigned bad = 0; bad < 6; ++bad)
                {
                    auto invalid = request;
                    if (bad == 0) invalid.expectedContainerRevision = id<ContainerRevision>(999);
                    if (bad == 1) invalid.count = 2;
                    if (bad == 2) invalid.prototypeId = id<ItemPrototypeId>(999);
                    if (bad == 3) invalid.containerId = id<ContainerId>(123);
                    if (bad == 4) invalid.interactionOrigin = Position3(10000000, 10000000, 10000000);
                    if (bad == 5) invalid.kind = InventoryTransactionKind::TakeAllFromContainer;
                    require(!intent(multiService, invalid) && image(multiService) == beforePickup,
                        "Malformed, stale, distant or Take All acquisition bypassed validation");
                }
                auto rejected = pickup(multiService, 1, 3);
                require(rejected && rejected->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected && image(multiService) == beforePickup
                    && held(multiService, 1) == 0 && !multiService.hasLockedQuestProvenance(id<PlayerId>(1), keleyRing)
                    && sourceView(multiService, 1).stacks == originalBarrel,
                    "Failed acquisition write leaked inventory, receipt or source mutation");
                auto uncertain = pickup(multiService, 1, 3);
                require(uncertain && uncertain->commit([](auto) { return CanonicalDurabilityResult::Failed; })
                    == CanonicalDurabilityResult::Failed && image(multiService).empty(),
                    "Uncertain acquisition did not close authority");
                InventoryHost pickupRestart(multiDescriptor, multiManifest, *establishedRegistry, *crypto, beforePickup);
                auto& pickupOwner = dynamic_cast<InventoryService&>(pickupRestart.service());
                require(held(pickupOwner, 1) == 0 && !pickupOwner.hasLockedQuestProvenance(id<PlayerId>(1), keleyRing),
                    "Failed-write recovery retained an uncommitted grant or receipt");
                auto aliceIntent = intent(pickupOwner, command(pickupOwner, 1));
                auto bobIntent = intent(pickupOwner, command(pickupOwner, 2));
                require(aliceIntent && bobIntent, "Concurrent acquisition intents were not admitted from the same snapshot");
                auto alicePickup = pickupOwner.prepareNativePlayerTick(multiAuthority, id<ServerTick>(3), 1.f / 30,
                    std::move(aliceIntent), &world, {}, {});
                std::vector<std::byte> pickupCandidate;
                require(alicePickup && alicePickup->commit([&](auto bytes) {
                        pickupCandidate.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Committed;
                    }) == CanonicalDurabilityResult::Committed,
                    "Acquisition transaction did not commit");
                require(image(pickupOwner) == pickupCandidate,
                    "Acquisition did not install the durable inventory image");
                require(held(pickupOwner, 1) == 1 && held(pickupOwner, 2) == 0,
                    "Acquisition did not grant exactly one ring to the authenticated character");
                require(sourceView(pickupOwner, 1).stacks == originalBarrel,
                    "Acquisition depleted or changed the authored source");
                auto foreignStack = command(pickupOwner, 2);
                const auto aliceInventory = view(pickupOwner, 1).playerInventory.front();
                const auto aliceRing = std::ranges::find(aliceInventory.stacks,
                    id<ItemPrototypeId>(MWWorld::inventoryRecordId(keleyRing)), &CanonicalItemStack::prototypeId);
                require(aliceRing != aliceInventory.stacks.end(), "A's acquired ring identity missing");
                foreignStack.stackId = aliceRing->stackId;
                require(!intent(pickupOwner, foreignStack) && held(pickupOwner, 2) == 0,
                    "B used another owner's ring as a container acquisition source");
                auto staleBob = pickupOwner.prepareNativePlayerTick(multiAuthority, id<ServerTick>(4), 1.f / 30,
                    std::move(bobIntent), &world, {}, {});
                require(!staleBob && !intent(pickupOwner, command(pickupOwner, 1)),
                    "Simultaneous stale pickup or same-character replay duplicated a grant");
                // Stock contextual RemoveItem spends A's acquired ring; its durable right survives.
                const auto surrender = [&](InventoryService& owner, uint64_t who, uint64_t tick) {
                    const auto menu = owner.projectPersonalDialogue(multiAuthority, id<SessionId>(who),
                        id<ServerTick>(tick), id<CanonicalRevision>(tick));
                    const auto status = std::ranges::find_if(menu, [](const auto& value) { return value.story == 951; });
                    require(status != menu.end(), "Acquisition story menu unavailable");
                    DialogueIntent request;
                    request.story = 951; request.speaker = defs[0].encounter->reference; request.life = 1;
                    request.revision = status->revision;
                    request.topic = "fargoth_ring_topic";
                    std::unique_ptr<PreparedNativeInventory> pending;
                    const auto* session = multiAuthority.findActiveSession(id<SessionId>(who));
                    const auto* player = multiAuthority.findPlayer(session->playerId());
                    ServerCommandProposal surrenderProposal(session->sessionId(), session->sessionGeneration(),
                        id<CommandSequence>(100 + tick), id<CommandId>(100 + tick), id<CanonicalRevision>(tick),
                        EntityPrecondition(session->entityId(), player->entityRevision(), player->authorityEpoch()),
                        DialogueIntentCommandProposal{ClientDialogueIntent{session->sessionId(), session->sessionGeneration(),
                            id<CommandSequence>(100 + tick), id<CommandId>(100 + tick), id<CanonicalRevision>(tick), request}});
                    require(owner.appendDialogueIntent(multiAuthority, surrenderProposal, pending, &world),
                        "Acquired ring surrender was not admitted");
                    return owner.prepareNativePlayerTick(multiAuthority, id<ServerTick>(tick), 1.f / 30,
                        std::move(pending), &world, {}, {});
                };
                auto surrenderA = surrender(pickupOwner, 1, 5);
                const auto beforeSurrender = image(pickupOwner);
                require(surrenderA && surrenderA->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                        == CanonicalDurabilityResult::Rejected && image(pickupOwner) == beforeSurrender
                    && held(pickupOwner, 1) == 1,
                    "Failed surrender leaked consumption or progression");
                require(surrenderA->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed && held(pickupOwner, 1) == 0
                    && held(pickupOwner, 2) == 0 && !intent(pickupOwner, command(pickupOwner, 1)),
                    "Surrender renewed A's spent right or consumed B's ring");
                const auto spentSaved = image(pickupOwner);
                InventoryHost spentRestart(multiDescriptor, multiManifest, *establishedRegistry, *crypto, spentSaved);
                auto& spentOwner = dynamic_cast<InventoryService&>(spentRestart.service());
                require(held(spentOwner, 1) == 0 && held(spentOwner, 2) == 0
                    && !intent(spentOwner, command(spentOwner, 1)),
                    "Restart renewed A's spent acquisition right");
                auto bobRetry = pickup(spentOwner, 2, 6);
                require(bobRetry && bobRetry->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed
                    && held(spentOwner, 1) == 0 && held(spentOwner, 2) == 1
                    && spentOwner.hasLockedQuestProvenance(id<PlayerId>(1), keleyRing)
                    && spentOwner.hasLockedQuestProvenance(id<PlayerId>(2), keleyRing)
                    && !intent(spentOwner, command(spentOwner, 2))
                    && sourceView(spentOwner, 2).stacks == originalBarrel,
                    "B could not independently acquire after A's surrender and restart");
                auto finishB = surrender(spentOwner, 2, 7);
                require(finishB && finishB->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed
                    && held(spentOwner, 1) == 0 && held(spentOwner, 2) == 0
                    && sourceView(spentOwner, 2).stacks == originalBarrel,
                    "B could not finish independently after A's surrender and restart");
                std::cout << "quest acquisition: authenticated authored source, bounded identity/reach/revisions, atomic grant+receipt, rejected/uncertain writes, concurrent stale retry, A surrender/spent restart, B independent completion\n";
                const auto multiSaved = image(spentOwner);
                InventoryHost multiRestart(multiDescriptor, multiManifest, *establishedRegistry, *crypto, multiSaved);
                require(image(multiRestart.service()) == multiSaved,
                    "Multi-cell scripted-NPC campaign failed exact recovery");
            };
            if (questAcquisition)
            {
                checkAcquisition();
                return;
            }
            auto initialized = native.prepareNativeTick(authority, id<ServerTick>(1), 1.f/30, {}, &world);
            require(initialized && initialized->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Fresh character campaign could not initialize a frozen tick");
            const auto fresh = image(service);
            auto unavailableAppearance = *completed[0].appearance();
            unavailableAppearance.head = id<HeadRecordId>(*characterRecordId(unavailableAppearance.sex == CharacterSex::Female
                ? "chargen_missing_head_f" : "chargen_missing_head_m"));
            auto unavailable = CharacterProfile::restore(completed[0].lifecycle(), completed[0].phase(), completed[0].name(),
                unavailableAppearance, completed[0].characterClass(), completed[0].birthsign(), completed[0].derived(),
                std::vector(completed[0].startingInventory().begin(), completed[0].startingInventory().end()), completed[0].revision());
            require(unavailable && !native.prepareCharacterCompletion(authority, id<PlayerId>(1), *unavailable, id<ServerTick>(2))
                && image(service) == fresh, "Missing selected appearance mesh completed or mutated a character");
            if (const auto* beastRace = catalog->find(id<RaceRecordId>(*characterRecordId("argonian")));
                !storyWander && beastRace && !beastRace->appearances.empty()
                && source.store().get<ESM::Clothing>().search(ESM::RefId::stringRefId("common_shoes_01")))
            {
                const std::vector<StartingItem> beastStarters{starting,
                    {id<ItemPrototypeId>(MWWorld::inventoryRecordId(ESM::RefId::stringRefId("common_shoes_01"))), 1,
                        uint8_t(MWWorld::InventoryStore::Slot_Boots)}};
                const auto beastDerived = catalog->construction()->derive(beastRace->appearances.front(),
                    *completed[0].characterClass(), *completed[0].birthsign());
                require(beastDerived.has_value(), "Beast race derivation failed");
                auto beastProfile = CharacterProfile::restore(completed[0].lifecycle(), completed[0].phase(),
                    completed[0].name(), beastRace->appearances.front(), completed[0].characterClass(),
                    completed[0].birthsign(), *beastDerived, beastStarters, completed[0].revision());
                auto beastPrepared = beastProfile
                    ? native.prepareCharacterCompletion(authority, id<PlayerId>(1), *beastProfile, id<ServerTick>(2))
                    : nullptr;
                auto beastPreview = beastPrepared
                    ? service.projectInventory(authority, id<SessionId>(1), id<ServerTick>(2), id<CanonicalRevision>(2), beastPrepared.get())
                    : std::nullopt;
                require(beastPreview && beastPreview->playerInventory.front().stacks.size() == 2
                    && beastPreview->playerInventory.front().equipment.size() == 1
                    && beastPreview->playerInventory.front().equipment.front().slot == EquipmentSlot::Shirt,
                    "Beast race starting footwear rejected completion or equipped restricted slot");
            }
            auto abandoned = native.prepareCharacterCompletion(authority, id<PlayerId>(1), completed[0], id<ServerTick>(2));
            require(bool(abandoned), "Concrete native completion did not prepare");
            auto preview = service.projectInventory(authority, id<SessionId>(1), id<ServerTick>(2), id<CanonicalRevision>(2), abandoned.get());
            require(preview && preview->playerInventory.front().stacks.size() == expectedStarters.size(),
                "Completion inventory missing from staged projection");
            require(preview->equipment && preview->equipment->characterBodies
                && preview->equipment->appearances == std::vector<PublicPlayerAppearance>{{id<PlayerId>(1), *completed[0].appearance()}},
                "Staged completion did not project only the established public body");
            require(image(service) == fresh && !native.characterBinding().mCharacters[0], "Completion preparation leaked a body");
            abandoned.reset();
            const auto cancelledView = service.projectInventory(authority, id<SessionId>(1), id<ServerTick>(2), id<CanonicalRevision>(2));
            require(cancelledView && cancelledView->equipment->characterBodies && cancelledView->equipment->appearances.empty(),
                "Cancelled completion leaked public appearance");
            auto pending = native.prepareCharacterCompletion(authority, id<PlayerId>(1), completed[0], id<ServerTick>(2));
            require(pending && pending->commit([](auto) { return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                && image(service) == fresh, "Rejected native completion leaked state");
            require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Rejected completion could not retry");
            require(native.allowsPlayerMovement(id<PlayerId>(1)) && !native.allowsPlayerMovement(id<PlayerId>(2)),
                "Completion leaked another player's lifecycle");
            require(!native.prepareCharacterCompletion(authority, id<PlayerId>(1), completed[0], id<ServerTick>(3)),
                "Established native body accepted duplicate completion");
            const auto first = image(service);
            service.synchronizeCells(authority);
            auto completionTick = native.prepareNativeTick(authority, id<ServerTick>(2), 1.f/30, {}, &world);
            require(completionTick && completionTick->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed,
                "Chargen consumed the pending scheduler tick and stopped replication");
            auto stale = native.prepareCharacterCompletion(authority, id<PlayerId>(2), completed[1], id<ServerTick>(3));
            auto second = native.prepareCharacterCompletion(authority, id<PlayerId>(2), completed[1], id<ServerTick>(3));
            require(second && second->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Second native character completion failed");
            auto saved = image(service);
            require(stale && stale->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Rejected
                && image(service) == saved, "Stale native completion overwrote another installation");
            service.synchronizeCells(authority);
            auto secondCompletionTick = native.prepareNativeTick(authority, id<ServerTick>(3), 1.f/30, {}, &world);
            require(secondCompletionTick && secondCompletionTick->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                == CanonicalDurabilityResult::Committed, "Second completion consumed the pending scheduler tick");
            service.synchronizeCells(authority);
            std::vector<InventoryService::PlayerAiUpdate> dialogueSocial;
            if (personalIntents)
            {
                const auto socialImage = image(service);
                const auto savedCombat = readActorCampaign({reinterpret_cast<const char*>(socialImage.data()), socialImage.size()}).combat;
                for (size_t i = 0; i < 2; ++i)
                {
                    auto social = savedCombat->players[i]; social.bounty = i ? (dialogueDisposition ? 100000 : 29) : 11;
                    dialogueSocial.push_back({id<PlayerId>(i + 1), std::move(social)});
                }
            }
            auto gameplay = native.prepareNativeTick(authority, id<ServerTick>(4), 1.f/30, {}, {}, &world, dialogueSocial);
            require(gameplay && gameplay->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                "Completed native characters could not enter simulation");
            const auto offline = std::get<CanonicalServerState>(createCanonicalServerState(authority.players(), {}));
            if (personalScript)
            {
                const auto policy = native.characterBinding().mPersonalScripts;
                require(bool(policy), "Personal host policy absent");
                const auto state = [&](const auto& owner) {
                    const auto saved = image(owner);
                    return policy->restore(readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()}).personalScripts);
                };
                const auto counts = [&](const auto& owner) {
                    const auto values = state(owner);
                    std::vector<uint64_t> result;
                    for (const auto& entry : values)
                    {
                        if (personalBanks)
                        {
                            const auto local = [](const auto& value, std::string_view name) {
                                for (const auto& [key, number] : value.runtime.script.mLocals.mVariables)
                                    if (key == name) return number.getFloat();
                                throw std::runtime_error("Missing bank local");
                            };
                            const auto n = entry.runtime.tick;
                            const auto relay = n - (n >= 2 ? 1 : 0);
                            require(entry.members.size() == 1 && entry.members[0].tick == relay
                                && local(entry.runtime, "calls") == n && local(entry.runtime, "token") == n + 2 * relay
                                && local(entry.members[0], "calls") == 5 * n + relay
                                && local(entry.members[0], "phase") == .25f * n
                                && entry.runtime.runtime.globals.front().mValue.getInteger() == n + 10 * relay
                                && entry.runtime.runtime.script.mRunning && !entry.members[0].runtime.script.mRunning,
                                "Host bank lost typed/self locals, running flags or canonical globals");
                        }
                        else require(entry.runtime.runtime.script.mLocals.mVariables.front().second.getInteger() == entry.runtime.tick
                            && entry.runtime.runtime.globals.front().mValue.getInteger() == entry.runtime.tick,
                            "Personal host cursors/globals/locals diverged");
                        result.push_back(entry.runtime.tick);
                    }
                    return result;
                };
                if (personalIntents)
                {
                    
                    const auto scene = native.characterBinding().mNavigatingActor->snapshot();
                    auto closePlayers = std::vector(authority.players().begin(), authority.players().end());
                    for (size_t i = 0; i < closePlayers.size(); ++i)
                        closePlayers[i] = std::get<CanonicalPlayerEntityState>(
                            advanceCanonicalSpatialState(closePlayers[i], id<ServerTick>(4),
                                Transform(closePlayers[i].transform().cell(),
                                    Position3(int64_t((scene.mPosition[0] + (storyActivity ? 0 : i * 20)) * 1024),
                                        int64_t((scene.mPosition[1] + (storyActivity ? (i ? 60 : -60) : -20)) * 1024), 1024),
                                    closePlayers[i].transform().orientation()),
                                LinearVelocity3(0, 0, 0)));
                    authority = std::get<CanonicalServerState>(
                        createCanonicalServerState(closePlayers, authority.activeSessions()));
                    const auto combat = service.projectCombat(
                        authority, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4));
                    require(bool(combat), "Dialogue combat view missing");
                    const auto speaker = std::ranges::find_if(
                        combat->presentation(), [&](const auto& p) { return p.kind == 2 && p.id == scene.mActor; });
                    require(speaker != combat->presentation().end(), "Authoritative speaker life absent");
                    DialogueIntent request{ 91, speaker->id, speaker->life, 0, "passage_k61", -1 };
                    const auto proposal = [&](uint64_t session, uint64_t command, DialogueIntent intent) {
                        const auto* binding = authority.findActiveSession(id<SessionId>(session));
                        const auto* player = authority.findPlayer(binding->playerId());
                        ClientDialogueIntent wire{ binding->sessionId(), binding->sessionGeneration(),
                            id<CommandSequence>(command), id<CommandId>(command), id<CanonicalRevision>(4), intent };
                        return ServerCommandProposal(wire.sessionId, wire.sessionGeneration, wire.commandSequence,
                            wire.commandId, wire.observedCanonicalRevision,
                            EntityPrecondition(binding->entityId(), player->entityRevision(), player->authorityEpoch()),
                            DialogueIntentCommandProposal{ wire });
                    };
                    const auto prepare = [&](InventoryService& owner, uint64_t tick, uint64_t session, uint64_t command,
                                             DialogueIntent intent) {
                        std::unique_ptr<PreparedNativeInventory> input;
                        if (!owner.appendDialogueIntent(authority, proposal(session, command, intent), input, &world)) return std::unique_ptr<PreparedNativeInventory>{}; require(true,
                            "Authenticated dialogue intent rejected");
                        return owner.prepareNativePlayerTick(
                            authority, id<ServerTick>(tick), 1.f / 30, std::move(input), &world, {}, {});
                    };
                    if (sourceWaits && !npcBanks)
                    {
                        
                        const auto number = [](const auto& runtime, std::string_view name) {
                            for (const auto& [key, value] : runtime.runtime.script.mLocals.mVariables)
                                if (key == name) return value.getFloat();
                            throw std::runtime_error("Source-wait local missing");
                        };
                        const auto bob = [&](const auto& owner) {
                            const auto values = state(owner);
                            return *std::ranges::find_if(values, [](const auto& s) {
                                return s.last.character == 2 && s.last.story == 91;
                            });
                        };
                        const auto read = [](const auto& bytes) {
                            return readActorCampaign({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
                        };
                        auto begin = prepare(native, 5, 2, 101, request);
                        require(begin && begin->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed, "B's source-dependent bank did not start");
                        require(bob(service).runtime.runtime.script.mRunning && bob(service).dialogue.entries.empty(),
                            "Starting a source wait granted quest credit");
                        auto establishedRecords = records;
                        for (size_t i = 0; i < establishedRecords.size(); ++i)
                        {
                            establishedRecords[i].characterProfile = completed[i];
                            establishedRecords[i].savedPlayer = authority.players()[i];
                        }
                        auto establishedRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                            PlayerIdentityRegistry::create(*crypto, storage, establishedRecords));
                        auto run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, image(service));
                        uint64_t tick = 5, deathTick = 0;
                        std::vector<std::byte> deadImage;
                        PersonalScripts::Instance suspended;
                        const auto attack = [&](InventoryService& owner, uint64_t at, uint64_t attacker = 1) {
                            const auto* player = authority.findPlayer(id<PlayerId>(attacker));
                            ClientMeleeAttackCommand command{id<SessionId>(attacker), SessionGeneration::initial(),
                                id<CommandSequence>(at), id<CommandId>(at), id<CanonicalRevision>(at),
                                id<ActorId>(request.speaker), id<ServerTick>(at), id<CombatRevision>(at),
                                id<CombatRevision>(at), MeleeAttackType::Chop, 1.f};
                            ServerCommandProposal input(id<SessionId>(attacker), SessionGeneration::initial(), command.commandSequence,
                                command.commandId, command.observedCanonicalRevision,
                                EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()),
                                MeleeAttackCommandProposal(command));
                            return owner.prepareMeleeAttack(authority, input, id<ServerTick>(at));
                        };
                        for (; tick < 605 && !deathTick;)
                        {
                            auto& owner = dynamic_cast<InventoryService&>(run->service()); owner.synchronizeCells(authority);
                            const auto previous = image(owner); const auto before = bob(owner);
                            const auto core = read(previous);
                            const bool launch = (!core.combat->swings[0] || !core.combat->swings[0]->pending())
                                && !core.combat->hitRecoveryTicks[0];
                            auto input = launch ? attack(owner, tick + 1) : std::unique_ptr<PreparedNativeInventory>{};
                            if (launch) require(bool(input), "A's source-killing melee input rejected");
                            const auto sceneBefore = owner.characterBinding().mNavigatingActor->image();
                            auto pending = owner.prepareNativePlayerTick(authority, id<ServerTick>(++tick), 1.f/30,
                                std::move(input), &world, {}, {});
                            require(bool(pending), "Source-death gameplay transaction absent");
                            std::vector<std::byte> candidate;
                            require(pending->commit([&](auto bytes) {
                                candidate.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected;
                            }) == CanonicalDurabilityResult::Rejected && image(owner) == previous
                                && owner.characterBinding().mNavigatingActor->image() == sceneBefore,
                                "Rejected source death/wait leaked gameplay, banks or scene");
                            const auto proposed = read(candidate);
                            if (healthReads && !proposed.life->respawnTick)
                            {
                                const auto stories = policy->restore(proposed.personalScripts);
                                const auto& b = *std::ranges::find_if(stories, [](const auto& s) {
                                    return s.last.character == 2 && s.last.story == 91;
                                });
                                const auto& h = proposed.combat->actors[2][8];
                                require(number(b.runtime, "health") == h[2] && number(b.members[0], "health") == h[2]
                                    && std::abs(number(b.runtime, "ratio") - h[2] / (h[0] + h[1])) < .00001f,
                                    "Scheduled health read differs from the staged gameplay actor");
                            }
                            if (proposed.life->respawnTick)
                            {
                                const auto proposedStories = policy->restore(proposed.personalScripts);
                                const auto& wait = *std::ranges::find_if(proposedStories, [](const auto& s) {
                                    return s.last.character == 2 && s.last.story == 91;
                                });
                                require(proposed.life->deaths.back().killer == 1 && proposed.life->deaths.back().killerKind == 1
                                    && wait.sourceWait && wait.sourceWait->invocation.sourceReference == request.speaker
                                    && wait.sourceWait->invocation.sourceLife == 1 && wait.sourceWait->sinceTick == tick
                                    && wait.sourceWait->respawnTick == proposed.life->respawnTick
                                    && wait.runtime.tick == before.runtime.tick && wait.last == before.last
                                    && wait.clockTicks == before.clockTicks
                                    && number(wait.runtime, "calls") == number(before.runtime, "calls")
                                    && number(wait.runtime, "phase") == number(before.runtime, "phase")
                                    && number(wait.members[0], "calls") == number(before.members[0], "calls")
                                    && wait.dialogue.entries.empty() && wait.eventCursor == before.eventCursor,
                                    "A's death granted B credit or failed late-bank/clock rollback");
                                deathTick = tick;
                            }
                            require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                == CanonicalDurabilityResult::Committed && image(owner) == candidate,
                                "Source death/wait did not install the complete accepted candidate");
                            if (deathTick) { deadImage = image(owner); suspended = bob(owner); }
                        }
                        if (!deathTick)
                        {
                            const auto failed = read(image(run->service()));
                            const auto pose = dynamic_cast<InventoryService&>(run->service()).characterBinding().mNavigatingActor->snapshot();
                            std::cerr << "source kill: npc-health=" << failed.combat->actors[2][8][2]
                                << " player-health=" << failed.combat->actors[0][8][2]
                                << " sword-skill=" << failed.combat->actors[0][11 + ESM::Skill::refIdToIndex(ESM::Skill::LongBlade)][0]
                                << " npc-position=" << pose.mPosition[0] << ',' << pose.mPosition[1] << '\n';
                        }
                        require(deathTick && suspended.sourceWait, "A did not kill B's required source");
                        if (fairOpportunities)
                        {
                            const auto decoded = read(deadImage);
                            auto stories = policy->restore(decoded.personalScripts);
                            auto& b = *std::ranges::find_if(stories, [](const auto& s) {
                                return s.last.character == 2 && s.last.story == 91;
                            });
                            b.reservedLife = 1; // An authored starting life cannot be a replacement opportunity.
                            const auto corrupt = policy->encode(stories);
                            auto invalid = deadImage;
                            const auto offset = decoded.personalScripts.data() - reinterpret_cast<const char*>(deadImage.data());
                            std::memcpy(invalid.data() + offset, corrupt.data(), corrupt.size());
                            bool rejected = false;
                            try { InventoryHost bad(descriptor, manifest, *establishedRegistry, *crypto, invalid); }
                            catch (const std::invalid_argument&) { rejected = true; }
                            require(rejected && image(run->service()) == deadImage,
                                "Recovery installed a reservation without a foreign source origin");
                        }
                        for (bool wrongLife : {true, false})
                        {
                            const auto decoded = read(deadImage);
                            auto corruptStories = policy->restore(decoded.personalScripts);
                            auto& blocked = *std::ranges::find_if(corruptStories, [](const auto& s) {
                                return s.last.character == 2 && s.last.story == 91;
                            });
                            if (wrongLife) ++blocked.sourceWait->invocation.sourceLife;
                            else ++blocked.sourceWait->respawnTick;
                            const auto corrupt = policy->encode(corruptStories);
                            require(corrupt.size() == decoded.personalScripts.size(), "Wait corruption changed frame bounds");
                            auto invalid = deadImage;
                            const auto offset = decoded.personalScripts.data() - reinterpret_cast<const char*>(deadImage.data());
                            std::memcpy(invalid.data() + offset, corrupt.data(), corrupt.size());
                            bool rejected = false;
                            try { InventoryHost bad(descriptor, manifest, *establishedRegistry, *crypto, invalid); }
                            catch (const std::invalid_argument&) { rejected = true; }
                            require(rejected && image(run->service()) == deadImage,
                                "Recovery installed a wait inconsistent with canonical death/life/deadline history");
                        }
                        const auto verifySilent = [&](auto& owner, const CanonicalServerState& players) {
                            owner.synchronizeCells(players);
                            const auto views = owner.projectPersonalDialogue(players, id<SessionId>(2),
                                id<ServerTick>(tick), id<CanonicalRevision>(tick));
                            require(views.size() == 2 && std::ranges::all_of(views, [](const auto& view) {
                                return view.response.empty() && view.messages.empty() && view.entries.empty() && view.quests.empty();
                            }), "Waiting reconnect/restart replayed output or false quest credit");
                        };
                        run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, deadImage);
                        require(image(run->service()) == deadImage && bob(run->service()).sourceWait == suspended.sourceWait,
                            "Waiting restart changed canonical banks/dependency/clock");
                        verifySilent(run->service(), authority);
                        auto sessions = std::vector(authority.activeSessions().begin(), authority.activeSessions().end());
                        const auto& old = sessions[1];
                        sessions[1] = std::get<CanonicalSessionProgress>(createCanonicalSessionProgress(old.sessionId(),
                            id<SessionGeneration>(2), old.playerId(), old.entityId(), old.highestContiguousFinalizedCommand(),
                            old.finalizedCommandHistory()));
                        const auto reconnect = std::get<CanonicalServerState>(createCanonicalServerState(authority.players(), sessions));
                        verifySilent(run->service(), reconnect);
                        require(image(run->service()) == deadImage, "New session generation changed the durable wait");
                        const auto deadline = read(deadImage).life->respawnTick;
                        for (; tick < deadline;)
                        {
                            auto& owner = dynamic_cast<InventoryService&>(run->service()); owner.synchronizeCells(authority);
                            const auto previous = image(owner); const auto sceneBefore = owner.characterBinding().mNavigatingActor->image();
                            const auto sharedBefore = owner.characterBinding().mSharedScript->restore(read(previous).sharedScript).tick;
                            auto pending = owner.prepareNativePlayerTick(authority, id<ServerTick>(++tick), 1.f/30,
                                {}, &world, {}, {});
                            require(bool(pending), "Waiting/respawn gameplay tick absent");
                            if (tick == deadline)
                                require(pending->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                                    == CanonicalDurabilityResult::Rejected && image(owner) == previous
                                    && owner.characterBinding().mNavigatingActor->image() == sceneBefore
                                    && bob(owner).sourceWait == suspended.sourceWait,
                                    "Rejected respawn/resume leaked the new life or changed the paused story");
                            require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                == CanonicalDurabilityResult::Committed, "Waiting/respawn commit failed");
                            const auto publicImage = image(owner);
                            require(read(publicImage).tick == tick
                                && owner.characterBinding().mSharedScript->restore(read(publicImage).sharedScript).tick == sharedBefore + 1,
                                "A personal source wait stopped the shared world/script clock");
                            const auto progress = bob(owner);
                            require(progress.dialogue.entries.empty() && progress.eventCursor == suspended.eventCursor,
                                "Death/respawn fabricated a quest event or journal credit");
                            if (tick < deadline)
                                require(progress.sourceWait == suspended.sourceWait && progress.clockTicks == suspended.clockTicks
                                    && progress.runtime.tick == suspended.runtime.tick
                                    && number(progress.runtime, "phase") == number(suspended.runtime, "phase"),
                                    "System wait advanced affected timers or bytecode");
                            else
                                require(!progress.sourceWait && progress.last.sourceLife == 2
                                    && progress.last.invocation == suspended.sourceWait->invocation.invocation
                                    && progress.clockTicks == suspended.clockTicks + 1
                                    && number(progress.runtime, "calls") == number(suspended.runtime, "calls") + 1
                                    && number(progress.members[0], "calls") == number(suspended.members[0], "calls") + 8
                                    && std::abs(number(progress.runtime, "phase") - number(suspended.runtime, "phase") - 1.f/30) < .00001f,
                                    "Correct canonical respawn did not resume the pending occurrence once");
                        }
                        const auto resumed = image(run->service());
                        require(read(resumed).life->generation == 2 && read(resumed).life->deaths == read(deadImage).life->deaths,
                            "Resume duplicated death history or NPC lives");
                        run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, resumed);
                        require(image(run->service()) == resumed, "Resumed restart changed bank/life/clock receipts");
                        verifySilent(run->service(), authority);
                        // A reconstructed old-life dialogue cannot turn the foreign death into quest credit.
                        auto& owner = dynamic_cast<InventoryService&>(run->service());
                        std::unique_ptr<PreparedNativeInventory> stale;
                        auto oldRequest = request; oldRequest.topic = "followup_p82"; oldRequest.revision = 1;
                        require(!owner.appendDialogueIntent(authority, proposal(2, 102, oldRequest), stale, &world)
                            && image(owner) == resumed, "Old-life source request granted quest credit after restart");
                        oldRequest.life = 2;
                        // A fresh process starts command IDs again at 101 in this
                        // fixture; current revision/life must admit the new occurrence.
                        const auto continuationCommand = healthReads ? 101 : 102;
                        auto continued = prepare(owner, tick + 1, 2, continuationCommand, oldRequest);
                        require(continued && image(owner) == resumed, "New-life dialogue did not stage from the resumed bank");
                        const auto outputs = owner.projectPersonalDialogue(authority, id<SessionId>(2),
                            id<ServerTick>(tick + 1), id<CanonicalRevision>(tick + 1), continued.get());
                        require(outputs[0].life == 2 && outputs[0].entries.size() == 1 && outputs[0].quests[0].index == 10,
                            "B could not continue the stock quest against the correct respawned life");
                        require(continued->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed && bob(owner).eventCursor == suspended.eventCursor + 1,
                            "Explicit new-life dialogue did not commit exactly one legitimate quest occurrence");
                        const auto earned = image(owner);
                        run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, earned);
                        run->service().synchronizeCells(authority);
                        const auto recoveredQuest = run->service().projectPersonalDialogue(authority, id<SessionId>(2),
                            id<ServerTick>(tick + 1), id<CanonicalRevision>(tick + 1));
                        require(image(run->service()) == earned && recoveredQuest[0].entries == outputs[0].entries
                            && recoveredQuest[0].messages.empty() && recoveredQuest[0].response.empty(),
                            "Legitimate continuation replayed credit/notices on restart");
                        if (lifeEvents)
                        {
                            ++tick; // The dialogue continuation also committed a scheduled step.
                            auto& resumedOwner = dynamic_cast<InventoryService&>(run->service());
                            require(!bob(resumedOwner).deathCursor
                                && !number(bob(resumedOwner).runtime, "deaths"), "Foreign death credited B on restart");
                            if (fairOpportunities)
                            {
                                require(resumedOwner.sourceOpportunityOwner() == 2
                                    && bob(resumedOwner).reservedLife == 2, "Wake/restart lost B's next opportunity");
                                for (unsigned attempt = 0; attempt < 30; ++attempt)
                                {
                                    const auto previous = image(resumedOwner);
                                    require(!attack(resumedOwner, tick + 1) && image(resumedOwner) == previous,
                                        "Repeated foreign attack entered B's reserved source life");
                                    auto advance = resumedOwner.prepareNativePlayerTick(authority, id<ServerTick>(++tick),
                                        1.f/30, {}, &world, {}, {});
                                    require(advance && advance->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                        == CanonicalDurabilityResult::Committed, "Reserved world tick failed");
                                    require(read(image(resumedOwner)).life->deaths.size() == 1
                                        && resumedOwner.sourceOpportunityOwner() == 2, "Foreign attempts consumed or released the reserved life");
                                }
                            }
                            bool credited = false;
                            for (const auto limit = tick + 400; tick < limit && !credited;)
                            {
                                auto& current = dynamic_cast<InventoryService&>(run->service()); current.synchronizeCells(authority);
                                const auto previous = image(current); const auto frame = read(previous);
                                const bool launch = (!frame.combat->swings[1] || !frame.combat->swings[1]->pending())
                                    && !frame.combat->hitRecoveryTicks[1];
                                auto input = launch ? attack(current, tick + 1, 2) : nullptr;
                                auto pending = current.prepareNativePlayerTick(authority, id<ServerTick>(++tick),
                                    1.f/30, std::move(input), &world, {}, {});
                                require(bool(pending), "B's eligible source combat tick absent");
                                std::vector<std::byte> candidate;
                                require(pending->commit([&](auto bytes) {
                                    candidate.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected;
                                }) == CanonicalDurabilityResult::Rejected && image(current) == previous
                                    && bob(current).deathCursor == 0,
                                    "Rejected own-death write consumed the cursor or installed credit");
                                const auto proposed = read(candidate);
                                if (proposed.life->respawnTick)
                                {
                                    const auto stories = policy->restore(proposed.personalScripts);
                                    const auto& b = *std::ranges::find_if(stories, [](const auto& s) {
                                        return s.last.character == 2 && s.last.story == 91;
                                    });
                                    require(proposed.life->generation == 2 && proposed.life->deaths.back().killer == 2
                                        && b.deathCursor == 2 && number(b.runtime, "deaths") == 1
                                        && number(b.members[0], "deaths") == 0 && !b.reservedLife,
                                        "Own stock OnDeath lost life attribution, duplicated bank credit, or retained the spent reservation");
                                    if (healthReads) require(number(b.runtime, "health") == proposed.combat->actors[2][8][2]
                                        && number(b.members[0], "health") == number(b.runtime, "health"),
                                        "Own death lost canonical health in the bank transaction");
                                    credited = true;
                                }
                                require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                    == CanonicalDurabilityResult::Committed && image(current) == candidate,
                                    "Retry did not commit the exact own-death/cursor candidate");
                            }
                            require(credited, "B could not earn an eligible source death");
                            const auto committed = image(run->service());
                            {
                                const auto decoded = read(committed);
                                auto stories = policy->restore(decoded.personalScripts);
                                auto& b = *std::ranges::find_if(stories, [](const auto& s) {
                                    return s.last.character == 2 && s.last.story == 91;
                                });
                                b.deathCursor = 1; // A's foreign life, despite otherwise valid story bounds.
                                const auto corrupt = policy->encode(stories);
                                auto invalid = committed;
                                const auto offset = decoded.personalScripts.data() - reinterpret_cast<const char*>(committed.data());
                                std::memcpy(invalid.data() + offset, corrupt.data(), corrupt.size());
                                bool rejected = false;
                                try { InventoryHost bad(descriptor, manifest, *establishedRegistry, *crypto, invalid); }
                                catch (const std::invalid_argument&) { rejected = true; }
                                require(rejected && image(run->service()) == committed,
                                    "Recovery installed a cursor credited to another character's death");
                            }
                            run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, committed);
                            require(image(run->service()) == committed && bob(run->service()).deathCursor == 2
                                && number(bob(run->service()).runtime, "deaths") == 1, "Cursor/credit restart was not exact");
                            auto& current = dynamic_cast<InventoryService&>(run->service()); current.synchronizeCells(authority);
                            auto duplicate = current.prepareNativePlayerTick(authority, id<ServerTick>(++tick),
                                1.f/30, {}, &world, {}, {});
                            require(duplicate && duplicate->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                == CanonicalDurabilityResult::Committed && bob(current).deathCursor == 2
                                && number(bob(current).runtime, "deaths") == 1, "Restart replayed an already consumed OnDeath");
                            std::cout << "life events host: foreign rollback; own stock melee/OnDeath; rejected writes/exact retry; "
                                "restart without duplicate credit" << (fairOpportunities ? "; repeated foreign attacks cannot consume B's reserved life" : "") << '\n';
                        }
                        if (!lifeEvents) std::cout << "source waits host: A's stock melee death; coherent wait/clock/bank rollback; "
                            "failed death and respawn writes; silent reconnect/restart; new-life single resume, no quest credit\n";
                        return;
                    }
                    if (storyParties)
                    {
                        require(policy->encounters() && policy->dialogues(),
                            "Canonical party policy absent");
                        auto established = records;
                        for (size_t i = 0; i < 2; ++i)
                        {
                            established[i].characterProfile = completed[i];
                            established[i].savedPlayer = authority.players()[i];
                        }
                        auto establishedRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                            PlayerIdentityRegistry::create(*crypto, storage, established));
                        const auto original = image(service);
                        std::vector<std::byte> proposed;

                        // 1. Atomic enrollment rejection and commit with InventoryHost recovery.
                        require(!native.applyPartyEnrollment(91, 501, id<PlayerId>(1), id<PlayerId>(2), false,
                                    [&](auto bytes) {
                                        proposed.assign(bytes.begin(), bytes.end());
                                        return CanonicalDurabilityResult::Rejected;
                                    })
                            && image(service) == original,
                            "Rejected party enrollment mutated service state");
                        require(native.applyPartyEnrollment(91, 501, id<PlayerId>(1), id<PlayerId>(2), false,
                                    [&](auto bytes) {
                                        proposed.assign(bytes.begin(), bytes.end());
                                        return CanonicalDurabilityResult::Committed;
                                    })
                            && image(service) == proposed
                            && state(service)[0].party.partyId == 501 && state(service)[1].party.partyId == 501
                            && state(service)[0].party.controller == 1 && state(service)[1].party.controller == 1
                            && !state(service)[1].party.helper,
                            "Compatible party enrollment failed");
                        {
                            InventoryHost enrolledRestart(descriptor, manifest, *establishedRegistry, *crypto, proposed);
                            require(image(enrolledRestart.service()) == proposed,
                                "Party enrollment failed exact InventoryHost recovery");
                            auto& partyCombat = dynamic_cast<InventoryService&>(enrolledRestart.service());
                            const auto read = [](const auto& bytes) {
                                return readActorCampaign({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
                            };
                            const size_t lbStat = 11 + size_t(ESM::Skill::refIdToIndex(ESM::Skill::LongBlade));
                            const float p2BeforeProgress = read(image(partyCombat)).combat->actors[1][lbStat][4];
                            uint64_t killTick = 4;
                            bool partyKilled = false;
                            for (; killTick < 605 && !partyKilled;)
                            {
                                partyCombat.synchronizeCells(authority);
                                const auto core = read(image(partyCombat));
                                const bool launch = (!core.combat->swings[0] || !core.combat->swings[0]->pending())
                                    && !core.combat->hitRecoveryTicks[0];
                                std::unique_ptr<PreparedNativeInventory> input;
                                if (launch)
                                {
                                    const auto* player = authority.findPlayer(id<PlayerId>(1));
                                    ClientMeleeAttackCommand command{id<SessionId>(1), SessionGeneration::initial(),
                                        id<CommandSequence>(killTick + 1), id<CommandId>(killTick + 1),
                                        id<CanonicalRevision>(killTick + 1), id<ActorId>(request.speaker),
                                        id<ServerTick>(killTick + 1), id<CombatRevision>(killTick + 1),
                                        id<CombatRevision>(killTick + 1), MeleeAttackType::Chop, 1.f};
                                    ServerCommandProposal swingInput(id<SessionId>(1), SessionGeneration::initial(),
                                        command.commandSequence, command.commandId, command.observedCanonicalRevision,
                                        EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()),
                                        MeleeAttackCommandProposal(command));
                                    input = partyCombat.prepareMeleeAttack(authority, swingInput, id<ServerTick>(killTick + 1));
                                    require(bool(input), "Party killer melee swing rejected");
                                }
                                auto step = partyCombat.prepareNativePlayerTick(
                                    authority, id<ServerTick>(++killTick), 1.f / 30, std::move(input), &world, {}, {});
                                require(step
                                    && step->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                        == CanonicalDurabilityResult::Committed,
                                    "Party combat tick failed");
                                const auto after = read(image(partyCombat));
                                if (after.life->respawnTick)
                                {
                                    require(after.combat->actors[1][lbStat][4] == p2BeforeProgress + 1.f
                                        && after.combat->actors[0][lbStat][4] > p2BeforeProgress + 1.f,
                                        "Party kill did not share combat skill XP progress with enrolled party member");
                                    partyKilled = true;
                                }
                            }
                            require(partyKilled, "Party killer did not defeat source in bounded ticks");
                            const auto postKillSaved = image(partyCombat);
                            InventoryHost postKillRestart(descriptor, manifest, *establishedRegistry, *crypto, postKillSaved);
                            require(image(postKillRestart.service()) == postKillSaved,
                                "Party kill XP state failed exact InventoryHost recovery");
                        }

                        // 2. Non-controller cannot initiate shared dialogue step; controller advances both into shared scope 2.
                        require(!prepare(native, 5, 2, 101, request),
                            "Non-controller was permitted to initiate shared party dialogue");
                        auto pending = prepare(native, 5, 1, 101, request);
                        require(pending
                            && native.physicalScope(id<PlayerId>(1), pending.get()) == 2
                            && native.physicalScope(id<PlayerId>(2), pending.get()) == 2,
                            "Party dialogue step did not place both compatible participants into shared encounter scope 2");
                        const auto viewA = native.projectPersonalDialogue(
                            authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), pending.get());
                        const auto viewB = native.projectPersonalDialogue(
                            authority, id<SessionId>(2), id<ServerTick>(5), id<CanonicalRevision>(5), pending.get());
                        require(viewA.size() == 2 && viewB.size() == 2
                            && viewA[0].encounter && viewB[0].encounter
                            && viewA[0].encounter->partyId == 501 && viewB[0].encounter->partyId == 501
                            && viewA[0].encounter->controller == 1 && viewB[0].encounter->controller == 1
                            && viewA[0].encounter->physicalScope == 2 && viewB[0].encounter->physicalScope == 2
                            && !viewA[0].encounter->helper && !viewB[0].encounter->helper
                            && viewA[0].encounter->separated && viewB[0].encounter->separated
                            && !viewA[0].response.empty()
                            && viewA[0].response.find("First native character") != std::string::npos
                            && !viewB[0].response.empty()
                            && viewB[0].response.find("Second native character") != std::string::npos,
                            "Party dialogue projection did not publish wire v4 encounter ownership and responses to both members");
                        const auto spatial = ServerApp::projectInterestViews(
                            authority, id<ServerTick>(5), id<CanonicalRevision>(5), true, &native, pending.get());
                        require(spatial && spatial->size() == 2
                            && (*spatial)[0].second.view().entries().size() == 2
                            && (*spatial)[1].second.view().entries().size() == 2,
                            "Shared party encounter scope hid co-enrolled party members from each other");
                        require(pending->commit([&](auto bytes) {
                                    proposed.assign(bytes.begin(), bytes.end());
                                    return CanonicalDurabilityResult::Committed;
                                }) == CanonicalDurabilityResult::Committed
                            && state(service)[0].activity && state(service)[1].activity
                            && state(service)[0].rewardReceipts.size() == 1 && state(service)[0].itemReceipts.size() == 4
                            && state(service)[1].rewardReceipts.size() == 1 && state(service)[1].itemReceipts.size() == 4,
                            "Party dialogue step did not commit activities and durable reward receipts for both members");

                        // 3. Shared escort activity steps once per tick for the party and updates both members.
                        auto step1 = native.prepareNativePlayerTick(authority, id<ServerTick>(6), 1.f / 30, {}, &world, {}, {});
                        require(step1
                            && step1->commit([&](auto bytes) {
                                   proposed.assign(bytes.begin(), bytes.end());
                                   return CanonicalDurabilityResult::Committed;
                               }) == CanonicalDurabilityResult::Committed
                            && state(service)[0].activity->steps == 2
                            && state(service)[1].activity->steps == 2
                            && state(service)[0].relocation == state(service)[1].relocation,
                            "Shared party escort step did not advance once for both members");

                        // 4. Leave/kick inside encounter separates scopes (2 and 3) while preserving rewards and recovery.
                        require(native.applyPartyLeave(91, id<PlayerId>(1), id<PlayerId>(2), false,
                                    [&](auto bytes) {
                                        proposed.assign(bytes.begin(), bytes.end());
                                        return CanonicalDurabilityResult::Committed;
                                    })
                            && native.physicalScope(id<PlayerId>(1)) == 2
                            && native.physicalScope(id<PlayerId>(2)) == 3
                            && state(service)[1].party.separated
                            && state(service)[1].rewardReceipts.size() == 1 && state(service)[1].itemReceipts.size() == 4,
                            "Controller kick in encounter did not separate scopes or preserve rewards");
                        {
                            InventoryHost splitRestart(descriptor, manifest, *establishedRegistry, *crypto, proposed);
                            require(image(splitRestart.service()) == proposed,
                                "Separated encounter party state failed exact InventoryHost recovery");
                        }

                        // 5. Rejoin as helper shares scope 2 and allows reservation combat access.
                        require(native.applyPartyEnrollment(91, 501, id<PlayerId>(1), id<PlayerId>(2), false,
                                    [&](auto bytes) {
                                        proposed.assign(bytes.begin(), bytes.end());
                                        return CanonicalDurabilityResult::Committed;
                                    })
                            && native.physicalScope(id<PlayerId>(1)) == 2
                            && native.physicalScope(id<PlayerId>(2)) == 2
                            && !state(service)[1].party.separated && !state(service)[1].party.helper
                            && native.applyPartyEnrollment(92, 502, id<PlayerId>(1), id<PlayerId>(2), true,
                                    [&](auto bytes) {
                                        proposed.assign(bytes.begin(), bytes.end());
                                        return CanonicalDurabilityResult::Committed;
                                    })
                            && native.sourceOpportunityAllows(1) && native.sourceOpportunityAllows(2),
                            "Live helper enrollment did not share scope 2 or allow reservation access");
                        {
                            InventoryHost helperRestart(descriptor, manifest, *establishedRegistry, *crypto, proposed);
                            require(image(helperRestart.service()) == proposed,
                                "Live helper enrollment failed exact InventoryHost recovery");
                        }
                        std::cout << "story parties host: compatible/helper enrollment, controller delegation, shared encounter scope, "
                            "per-character costs/rewards with durable receipts, shared escort stepping, kick/leave scope separation, "
                            "and exact InventoryHost recovery\n";
                        return;
                    }
                    if (storyActivity)
                    {
                        require(policy->encounters() && policy->dialogues(),
                            "Canonical activity/bank policy absent");
                        const auto number = [](const auto& runtime, std::string_view name) {
                            for (const auto& [key, value] : runtime.runtime.script.mLocals.mVariables)
                                if (key == name) return value.getFloat();
                            throw std::runtime_error("Activity bank local missing");
                        };
                        auto established = records;
                        for (size_t i = 0; i < 2; ++i) {
                            established[i].characterProfile = completed[i]; established[i].savedPlayer = authority.players()[i];
                        }
                        auto establishedRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                            PlayerIdentityRegistry::create(*crypto, storage, established));
                        const auto original = image(service);
                        const auto originalCampaign = readActorCampaign({reinterpret_cast<const char*>(original.data()), original.size()});
                        const auto sharedFrame = native.characterBinding().mNavigatingActor->image();
                        auto pending = prepare(native, 5, 1, 101, request);
                        require(pending && native.physicalScope(id<PlayerId>(1), pending.get()) != 1
                            && native.physicalScope(id<PlayerId>(2), pending.get()) == 1, "Activity did not isolate A before publication");
                        std::vector<std::byte> proposed;
                        require(pending->commit([&](auto bytes) { proposed.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected; })
                            == CanonicalDurabilityResult::Rejected && image(service) == original
                            && native.characterBinding().mNavigatingActor->image() == sharedFrame,
                            "Rejected activity start installed banks, NPC movement, loot or life");
                        require(pending->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                            && image(service) == proposed, "Activity start retry changed the durable candidate");
                        auto saved = image(service);
                        auto run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, saved);
                        require(image(run->service()) == saved, "Mid-route restart reset the activity");
                        const auto alice = [&](const auto& owner) { return state(owner)[0]; };
                        require(alice(run->service()).activity && alice(run->service()).activity->escort == (escortActivity && !storyWander)
                            && !alice(run->service()).activity->completed && !state(run->service())[1].activity,
                            "Package type, unfinished progress or B's starting opportunity changed");
                        auto& resumed = dynamic_cast<InventoryService&>(run->service()); resumed.synchronizeCells(authority);
                        const auto initialActivity = alice(resumed);
                        if (npcBanks)
                            require(initialActivity.clockTicks == 4 && initialActivity.scheduledTick == 5
                                && initialActivity.itemReceipts.size() == 4
                                && number(initialActivity.runtime, "items") >= 3.f
                                && number(initialActivity.members[0], "items") == number(initialActivity.runtime, "items")
                                && state(resumed)[1].itemReceipts.empty()
                                && number(state(resumed)[1].runtime, "items") < number(initialActivity.runtime, "items")
                                && number(initialActivity.runtime, "posx") == initialActivity.relocation->position[0]
                                && number(initialActivity.runtime, "posy") == initialActivity.relocation->position[1]
                                && number(initialActivity.members[0], "posx") == initialActivity.relocation->position[0]
                                && number(initialActivity.members[0], "posy") == initialActivity.relocation->position[1]
                                && number(initialActivity.runtime, "health") > 0 && number(initialActivity.runtime, "ratio") == 1.f
                                && number(initialActivity.members[0], "health") == number(initialActivity.runtime, "health")
                                && number(initialActivity.runtime, "stage") == 10.f
                                && number(initialActivity.members[0], "stage") == 10.f
                                && number(state(resumed)[1].runtime, "stage") == 0.f,
                                "Relocated/escorting NPC bank did not read its own private pose, journal stage, provenance items, and living stats");
                        std::vector<CanonicalSessionProgress> remaining;
                        for (const auto& session : authority.activeSessions()) if (session.playerId() == id<PlayerId>(2)) remaining.push_back(session);
                        const auto disconnected = std::get<CanonicalServerState>(createCanonicalServerState(authority.players(), remaining));
                        auto suspended = resumed.prepareNativePlayerTick(disconnected, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                        require(suspended && suspended->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                            && alice(resumed).activity == initialActivity.activity && alice(resumed).relocation == initialActivity.relocation
                            && (!npcBanks || (alice(resumed).clockTicks == initialActivity.clockTicks
                                && state(resumed)[1].clockTicks == 4)),
                            "Disconnect advanced or reset solo activity/bank");
                        const auto beforeStep = image(resumed);
                        auto step = resumed.prepareNativePlayerTick(authority, id<ServerTick>(7), 1.f/30, {}, &world, {}, {});
                        require(step && step->commit([&](auto bytes) { proposed.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected; })
                            == CanonicalDurabilityResult::Rejected && image(resumed) == beforeStep,
                            "Rejected activity step leaked pose or continuation");
                        require(step->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                            "Reconnect activity retry rejected its unchanged candidate");
                        require(image(resumed) == proposed, "Reconnect retry changed the activity candidate image");
                        if (alice(resumed).activity->steps != initialActivity.activity->steps + 1)
                            std::cerr << "Activity steps before=" << initialActivity.activity->steps << " after=" << alice(resumed).activity->steps
                                << " tick=" << alice(resumed).activity->tick << " completed=" << alice(resumed).activity->completed << '\n';
                        require(alice(resumed).activity->steps == initialActivity.activity->steps + 1
                            && (!npcBanks || (alice(resumed).clockTicks == initialActivity.clockTicks + 1
                                && number(alice(resumed).runtime, "posx") == alice(resumed).relocation->position[0]
                                && number(alice(resumed).members[0], "posx") == alice(resumed).relocation->position[0])),
                            "Reconnect caught up offline ticks or retried the package/bank twice");
                        auto uncertain = resumed.prepareNativePlayerTick(authority, id<ServerTick>(8), 1.f/30, {}, &world, {}, {});
                        require(uncertain && uncertain->commit([&](auto bytes) { proposed.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Failed; })
                            == CanonicalDurabilityResult::Failed && resumed.inventoryImage().empty(), "Uncertain AI step left authority open");
                        run = std::make_unique<InventoryHost>(descriptor, manifest, *establishedRegistry, *crypto, proposed);
                        require(image(run->service()) == proposed, "Uncertain activity restart did not install exact durable progress");
                        uint64_t tick = 8;
                        auto& current = dynamic_cast<InventoryService&>(run->service()); current.synchronizeCells(authority);
                        if (storyWander)
                        {
                            const auto publicPose = current.characterBinding().mNavigatingActor->snapshot().mPosition;
                            const auto start = alice(current).relocation->position;
                            float excursion = 0;
                            for (int n = 0; n < 360; ++n)
                            {
                                auto move = current.prepareNativePlayerTick(authority, id<ServerTick>(++tick), 1.f/30, {}, &world, {}, {});
                                require(move && move->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                                    "Private scripted wander failed to advance");
                                const auto a = alice(current);
                                excursion = std::max(excursion, std::hypot(a.relocation->position[0] - start[0], a.relocation->position[1] - start[1]));
                                require(!a.activity->completed && a.activity->wander && a.activity->wander->mDistance == 300
                                    && a.activity->wander->mShouldRepeat == 1 && !state(current)[1].activity
                                    && a.dialogue.quests.front().mState == 10,
                                    "Scripted wander completed immediately, lost parameters, advanced B or awarded quest credit");
                            }
                            std::cout << "private-wander excursion=" << excursion << " public-position-preserved="
                                << (current.characterBinding().mNavigatingActor->snapshot().mPosition == publicPose)
                                << " speed=" << alice(current).activity->walkSpeed << " steps=" << alice(current).activity->steps
                                << " start=" << start[0] << ',' << start[1] << ',' << start[2] << '\n';
                            require(excursion > 16 && current.characterBinding().mNavigatingActor->snapshot().mPosition == publicPose,
                                "Private wander stayed stationary or mutated the public source");
                            const auto checkpoint = image(current);
                            InventoryHost recovered(descriptor, manifest, *establishedRegistry, *crypto, checkpoint);
                            auto& resumedWander = dynamic_cast<InventoryService&>(recovered.service()); resumedWander.synchronizeCells(authority);
                            for (int n = 0; n < 30; ++n)
                            {
                                ++tick;
                                auto a = current.prepareNativePlayerTick(authority, id<ServerTick>(tick), 1.f/30, {}, &world, {}, {});
                                auto b = resumedWander.prepareNativePlayerTick(authority, id<ServerTick>(tick), 1.f/30, {}, &world, {}, {});
                                require(a && b, "Wander recovery could not prepare");
                                std::vector<std::byte> expected;
                                require(a->commit([&](auto bytes) { expected.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                                    && b->commit([&](auto bytes) { require(std::ranges::equal(bytes, expected), "Restart changed private wander RNG/path/clock"); return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                                    "Wander recovery commit failed");
                            }
                            auto bob = prepare(current, ++tick, 2, 101, request);
                            require(bob && bob->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                                && state(current)[1].activity && state(current)[1].activity->wander
                                && state(current)[1].activity->steps <= 1 && !state(current)[1].activity->completed,
                                "B could not independently start the retained scripted wander");
                            std::cout << "scripted wander host: excursion=" << excursion
                                << " private frames, independent A/B, exact RNG/path restart, offline pause, rejected/uncertain writes; no arrival credit/public mutation\n";
                            return;
                        }
                        while (!alice(current).activity->completed && tick < 180)
                        {
                            auto move = current.prepareNativePlayerTick(authority, id<ServerTick>(++tick), 1.f/30, {}, &world, {}, {});
                            require(move && move->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                                "Stock AI activity failed to advance");
                        }
                        const auto arrived = alice(current);
                        const auto extent = current.characterBinding().mNavigatingActor->selectedActorHalfExtents();
                        const float arrivalTolerance = escortActivity ? std::max({extent[0], extent[1], extent[2]}) : extent[2] + 64;
                        require(arrived.activity->completed && std::hypot(arrived.relocation->position[0] - 320,
                                arrived.relocation->position[1] + 32) <= arrivalTolerance
                            && arrived.dialogue.quests.front().mState == 10 && !state(current)[1].activity
                            && (!npcBanks || (arrived.clockTicks == 3 + arrived.activity->steps
                                && std::abs(number(arrived.runtime, "phase") - float(arrived.clockTicks) / 30.f) <= 1e-4f
                                && number(arrived.runtime, "posx") == arrived.relocation->position[0]
                                && number(arrived.runtime, "posy") == arrived.relocation->position[1]
                                && number(arrived.members[0], "posx") == arrived.relocation->position[0]
                                && number(arrived.members[0], "posy") == arrived.relocation->position[1]
                                && number(arrived.runtime, "health") > 0 && number(arrived.runtime, "ratio") == 1.f
                                && number(arrived.runtime, "deaths") == 0
                                && number(state(current)[1].runtime, "posx") == current.characterBinding().mNavigatingActor->snapshot().mPosition[0])),
                            "A did not reach its destination, arrival awarded progression, or B lost its opportunity/public pose");
                        const auto gearA = current.projectInventory(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick));
                        const auto gearB = current.projectInventory(authority, id<SessionId>(2), id<ServerTick>(tick), id<CanonicalRevision>(tick));
                        require(gearA && gearA->equipment && gearB && gearB->equipment
                            && gearA->equipment->motions.size() == 1 && gearB->equipment->motions.size() == 1
                            && gearA->equipment->motions.front().position == arrived.relocation->position
                            && gearB->equipment->motions.front().position == current.characterBinding().mNavigatingActor->snapshot().mPosition
                            && gearA->containers.empty() && current.projectCombat(authority, id<SessionId>(2), id<ServerTick>(tick), id<CanonicalRevision>(tick))->actors().size() == 1,
                            "A's destination/B's source visibility or scoped loot restrictions diverged");
                        const auto arrivedImage = image(current);
                        const auto campaign = readActorCampaign({reinterpret_cast<const char*>(arrivedImage.data()), arrivedImage.size()});
                        require(campaign.life->generation == originalCampaign.life->generation && campaign.life->deaths.empty()
                            && std::ranges::equal(campaign.inventory, (npcBanks ? readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()}) : originalCampaign).inventory), "Activity duplicated lives or public inventory/loot");
                        const std::span<const char> arrivedSpan(reinterpret_cast<const char*>(arrivedImage.data()), arrivedImage.size());
                        const auto personal = readActorCampaign(arrivedSpan).personalScripts;
                        for (const int mismatch : {0, 1, 2})
                        {
                            auto corrupt = policy->restore(personal);
                            if (mismatch == 0) corrupt[0].activity->tick = tick + 1;
                            else if (mismatch == 1) corrupt[0].relocation->position[0] += 1;
                            else corrupt[0].activity->destination[0] += 1;
                            const auto invalid = replaceActorCampaignPersonalScripts(arrivedSpan, policy->encode(corrupt));
                            bool rejected = false;
                            try { InventoryHost bad(descriptor, manifest, *establishedRegistry, *crypto, std::as_bytes(std::span(invalid))); }
                            catch (const std::invalid_argument&) { rejected = true; }
                            require(rejected && image(current) == arrivedImage, "Recovery installed a mismatched private frame/clock/destination");
                        }
                        // A's original causal receipt survives arrival and resumes silently.
                        auto duplicate = prepare(current, ++tick, 1, 101, request);
                        const auto quiet = current.projectPersonalDialogue(authority, id<SessionId>(1), id<ServerTick>(tick), id<CanonicalRevision>(tick), duplicate.get());
                        require(duplicate && quiet[0].response.empty() && quiet[0].messages.empty()
                            && duplicate->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                            && alice(current).activity == arrived.activity && alice(current).relocation == arrived.relocation,
                            "Duplicate departure replayed output or moved A's completed NPC");
                        auto bob = prepare(current, ++tick, 2, 101, request);
                        require(bob && bob->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                            && state(current)[1].activity && !state(current)[1].activity->completed
                            && state(current)[1].encounterLife == arrived.encounterLife && alice(current).relocation == arrived.relocation,
                            "B could not start its original opportunity independently of A");
                        const auto bothImage = image(current);
                        InventoryHost bothRestart(descriptor, manifest, *establishedRegistry, *crypto, bothImage);
                        require(image(bothRestart.service()) == bothImage && state(bothRestart.service())[0].activity->completed
                            && !state(bothRestart.service())[1].activity->completed,
                            "Restart merged activity progress or created another source life/loot");
                        auto& bobOwner = dynamic_cast<InventoryService&>(bothRestart.service()); bobOwner.synchronizeCells(authority);
                        while (!state(bobOwner)[1].activity->completed && tick < 360)
                        {
                            auto move = bobOwner.prepareNativePlayerTick(authority, id<ServerTick>(++tick), 1.f/30, {}, &world, {}, {});
                            require(move && move->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                                "B's retained stock activity could not advance");
                        }
                        require(state(bobOwner)[1].activity->completed && alice(bobOwner).activity == arrived.activity
                            && alice(bobOwner).relocation == arrived.relocation
                            && (!npcBanks || (number(state(bobOwner)[1].runtime, "posx") == state(bobOwner)[1].relocation->position[0]
                                && number(state(bobOwner)[1].members[0], "posx") == state(bobOwner)[1].relocation->position[0]
                                && number(state(bobOwner)[1].runtime, "stage") == 10.f
                                && state(bobOwner)[1].itemReceipts.size() == 4
                                && alice(bobOwner).itemReceipts.size() == 4
                                && number(state(bobOwner)[1].runtime, "items") == number(alice(bobOwner).runtime, "items")
                                && number(alice(bobOwner).runtime, "posx") == arrived.relocation->position[0])),
                            "B could not finish independently or A's destination/bank reset");
                        if (npcBanks) checkAcquisition();
                        std::cout << (npcBanks ? "story npc banks host: stock AiEscort player + private bank/member continuation, GetSecondsPassed, GetPos/GetAngle, GetHealth/GetHealthGetRatio, provenance GetItemCount/AddItem/RemoveItem; "
                            : (std::string("story activity host: stock ") + (escortActivity ? "AiEscort player" : "AiTravel") + "; "))
                            << "A reaches destination, B retains and completes original opportunity; rejected/uncertain start/step writes; "
                            "disconnect suspension, exact mid-route/arrival/two-scope restart; no duplicate life/public loot or completion rewards\n";
                        return;
                    }
                    if (storyEncounter)
                    {
                        require(service.hasStoryEncounters(), "V86 encounter policy absent");
                        const auto original = image(service);
                        const auto sceneImage = native.characterBinding().mNavigatingActor->image();
                        auto alice = prepare(native, 5, 1, 101, request);
                        require(alice && native.physicalScope(id<PlayerId>(1), alice.get()) != 1
                            && native.physicalScope(id<PlayerId>(1)) == 1
                            && native.physicalScope(id<PlayerId>(2), alice.get()) == 1,
                            "Encounter was not detached or crossed characters");
                        const auto verifyView = [&](InventoryService& owner, const PreparedNativeInventory* candidate,
                            uint64_t tick, bool aliceRemoved, bool bobRemoved) {
                            for (uint64_t observer : {1u, 2u})
                            {
                                const bool removed = observer == 1 ? aliceRemoved : bobRemoved;
                                const auto gear = owner.projectInventory(authority, id<SessionId>(observer),
                                    id<ServerTick>(tick), id<CanonicalRevision>(tick), candidate);
                                const auto fight = owner.projectCombat(authority, id<SessionId>(observer),
                                    id<ServerTick>(tick), id<CanonicalRevision>(tick), candidate);
                                require(gear && gear->equipment && fight,
                                    "Encounter projection unavailable");
                                require(removed && storyRelocation ? gear->equipment->hiddenActors.empty()
                                        && gear->equipment->actors.size() == 1 && gear->equipment->motions.size() == 1
                                        && gear->equipment->motions.front().position == std::array<float, 3>{200, -32, 1}
                                        && std::abs(gear->equipment->motions.front().yaw - 1.5707963f) < .000001f
                                        && gear->containers.empty() && fight->actors().empty()
                                    : removed ? gear->equipment->hiddenActors == std::vector<uint64_t>{request.speaker}
                                        && gear->equipment->actors.empty() && gear->equipment->motions.empty()
                                        && fight->actors().empty()
                                    : gear->equipment->hiddenActors.empty() && gear->equipment->actors.size() == 1
                                        && fight->actors().size() == 1,
                                    "NPC visibility and combat disagreed about scope");
                                const auto spatial = ServerApp::projectInterestViews(authority, id<ServerTick>(tick),
                                    id<CanonicalRevision>(tick), true, &owner, candidate);
                                require(spatial && spatial->size() == 2
                                    && (*spatial)[observer - 1].second.view().entries().size()
                                        == ((aliceRemoved || bobRemoved) ? 1 : 2),
                                    "Spatial peer interest crossed physical scope");
                                require(gear->equipment->members.size() == ((aliceRemoved || bobRemoved) ? 1 : 2)
                                    && fight->players().size() == ((aliceRemoved || bobRemoved) ? 0 : 1),
                                    "Peer bodies/combat crossed scope");
                                const auto decoded = decodeLatestWinsEquipmentSnapshot(encodeLatestWinsEquipmentSnapshot(*gear->equipment));
                                const auto* decodedGear = std::get_if<LatestWinsEquipmentSnapshot>(&decoded);
                                require(decodedGear && *decodedGear == *gear->equipment, "Encounter suppression did not round-trip");
                            }
                        };
                        verifyView(native, alice.get(), 5, true, false);
                        const auto leaves = ServerApp::projectInterestChanges(authority, authority,
                            id<ServerTick>(5), id<CanonicalRevision>(5), true, &native, alice.get());
                        require(leaves && leaves->size() == 2 && std::ranges::all_of(*leaves, [](const auto& delivery) {
                            return delivery.observations.changes().size() == 1
                                && delivery.observations.changes().front().kind == ObservationChangeKind::Leave;
                        }), "Scope entry did not remove prior reliable peer observations");
                        std::unique_ptr<PreparedNativeInventory> pair;
                        require(native.appendDialogueIntent(authority, proposal(1, 101, request), pair, &world)
                            && native.appendDialogueIntent(authority, proposal(2, 101, request), pair, &world),
                            "Paired Disable exceeded the bounded discovery/retry budget");
                        pair = native.prepareNativePlayerTick(authority, id<ServerTick>(5), 1.f / 30,
                            std::move(pair), &world, {}, {});
                        require(bool(pair), "Paired encounter preparation failed");
                        verifyView(native, pair.get(), 5, true, true);
                        require(pair->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                            == CanonicalDurabilityResult::Rejected && image(service) == original,
                            "Paired encounter rejection leaked either character's scope");
                        require(alice->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                            == CanonicalDurabilityResult::Rejected && image(service) == original
                            && native.characterBinding().mNavigatingActor->image() == sceneImage,
                            "Rejected encounter write leaked gameplay, resources or collision");
                        verifyView(native, nullptr, 4, false, false);
                        auto committed = prepare(native, 5, 1, 101, request);
                        require(committed && committed->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed, "Private Disable did not commit");
                        verifyView(native, nullptr, 5, true, false);
                        const auto saved = image(service);
                        const auto beforeCampaign = readActorCampaign({reinterpret_cast<const char*>(original.data()), original.size()});
                        const auto afterCampaign = readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()});
                        require(std::ranges::equal(beforeCampaign.inventory, afterCampaign.inventory)
                            && beforeCampaign.combat->actors[2] == afterCampaign.combat->actors[2]
                            && beforeCampaign.life->generation == afterCampaign.life->generation,
                            "A's removal changed B's public NPC inventory/resources/life");
                        const auto scopes = state(service);
                        require(scopes[0].encounterLife == request.life && scopes[1].encounterLife == 0
                            && scopes[2].encounterLife == 0 && scopes[3].encounterLife == 0,
                            "Disable crossed other character/story banks");
                        if (storyRelocation)
                            require(policy->encounters() && scopes[0].relocation
                                && scopes[0].runtime.runtime.globals.front().mValue.getInteger() == 200
                                && !scopes[1].relocation,
                                "Relocation lost staged source lookup or descriptor return policy");
                        // Collision and projectile queries share actual stock Bullet bodies.
                        auto& room = *native.characterBinding().mNavigatingActor;
                        const auto npc = room.snapshot();
                        const std::array<float, 3> from{npc.mPosition[0] - 100, npc.mPosition[1], npc.mPosition[2] + 64};
                        const std::array<float, 3> to{npc.mPosition[0] + 100, npc.mPosition[1], npc.mPosition[2] + 64};
                        const auto publicHit = room.projectileContact(from, to);
                        require(publicHit && publicHit->actor == request.speaker, "Shared encounter NPC hull absent");
                        const std::array hidden{request.speaker};
                        const std::array rollbackHidden{request.speaker, request.speaker};
                        bool hiddenHit = false;
                        try { room.withHiddenActors(rollbackHidden, [&] {
                            const auto hit = room.projectileContact(from, to);
                            hiddenHit = !hit || hit->actor != request.speaker;
                            throw std::runtime_error("injected scope query rollback");
                        }); } catch (const std::runtime_error&) {}
                        require(hiddenHit && room.projectileContact(from, to)->actor == request.speaker,
                            "Scoped collision leaked an invisible blocker or failed rollback");
                        if (storyRelocation)
                        {
                            const std::array<float, 3> destination{200, -32, 1};
                            const auto beforePose = room.image();
                            bool originClear = false, destinationHit = false;
                            try { room.withActorPose(request.speaker, destination, 1.5707963f, [&] {
                                const auto origin = room.projectileContact(from, to);
                                const auto hit = room.projectileContact({155, -32, 65}, {245, -32, 65});
                                originClear = !origin || origin->actor != request.speaker;
                                destinationHit = hit && hit->actor == request.speaker;
                                throw std::runtime_error("injected pose query rollback");
                            }); } catch (const std::runtime_error&) {}
                            require(originClear && destinationHit && room.projectileContact(from, to)->actor == request.speaker
                                && room.image() == beforePose,
                                "Relocation hull differed from visibility or leaked after exception");
                        }
                        auto walkingScene = native.characterBinding().mCreateActorSet({});
                        const auto record = ESM::RefId::stringRefId("npc_door_actor");
                        const std::array bodies{DynamicActorBody{PlayerHullBase, record,
                            {npc.mPosition[0], npc.mPosition[1] - 120, npc.mPosition[2] + 1}, 0,
                            native.characterBinding().mEngineCells.at(authority.players()[0].transform().cell()),
                            std::make_shared<const ESM::NPC>(*source.store().get<ESM::NPC>().find(record))}};
                        walkingScene->bindPlayers(source, bodies);
                        auto& walker = walkingScene->forPlayer(PlayerHullBase);
                        const auto walkingStart = walker.image();
                        const auto walk = [&](bool removed) {
                            for (size_t tick = 0; tick < 45; ++tick)
                            {
                                std::unique_ptr<InteriorActorScene::Prepared> step;
                                const auto prepareStep = [&] { step = walker.prepareControlled(
                                    ActorMovement{.enabled = true, .walkSpeed = 200}, {0, 1, 0}, 0, 0); };
                                if (removed && storyRelocation) walkingScene->withActorPose(request.speaker, {200, -32, 1}, 1.5707963f, prepareStep);
                                else if (removed) walkingScene->withHiddenActors(hidden, prepareStep);
                                else prepareStep();
                                walker.install(*step);
                            }
                            return walker.snapshot().mPosition[1];
                        };
                        const float sharedStop = walk(false);
                        auto resetWalker = walker.prepareRestore(walkingStart); walker.install(*resetWalker);
                        const float privatePassage = walk(true);
                        require(sharedStop < npc.mPosition[1] && privatePassage > npc.mPosition[1] + 50,
                            "Stock controlled movement disagreed with scoped NPC collision");
                        const auto attackProposal = [&](uint64_t sessionId) {
                            const auto* session = authority.findActiveSession(id<SessionId>(sessionId));
                            const auto* player = authority.findPlayer(session->playerId());
                            ClientMeleeAttackCommand attack{session->sessionId(), session->sessionGeneration(),
                                id<CommandSequence>(202), id<CommandId>(202), id<CanonicalRevision>(5),
                                id<ActorId>(request.speaker), id<ServerTick>(5), id<CombatRevision>(5),
                                id<CombatRevision>(5), MeleeAttackType::Chop, 1.f};
                            return ServerCommandProposal(attack.sessionId, attack.sessionGeneration,
                                attack.commandSequence, attack.commandId, attack.observedCanonicalRevision,
                                EntityPrecondition(session->entityId(), player->entityRevision(), player->authorityEpoch()),
                                MeleeAttackCommandProposal(attack));
                        };
                        require(!native.prepareMeleeAttack(authority, attackProposal(1), id<ServerTick>(6))
                            && native.prepareMeleeAttack(authority, attackProposal(2), id<ServerTick>(6)),
                            "A could attack its removed NPC or B lost shared combat eligibility");
                        std::unique_ptr<PreparedNativeInventory> invalid;
                        auto fresh = request; fresh.revision = 1;
                        require(!native.appendDialogueIntent(authority, proposal(1, 102, fresh), invalid, &world)
                            && !invalid && image(service) == saved, "Removed source accepted fresh lookup/dialogue");
                        auto established = records;
                        for (size_t i = 0; i < 2; ++i) {
                            established[i].characterProfile = completed[i]; established[i].savedPlayer = authority.players()[i];
                        }
                        auto restoredRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                            PlayerIdentityRegistry::create(*crypto, storage, established));
                        InventoryHost restart(descriptor, manifest, *restoredRegistry, *crypto, saved);
                        auto& restored = dynamic_cast<InventoryService&>(restart.service());
                        require(image(restored) == saved && restored.physicalScope(id<PlayerId>(1)) != 1,
                            "Restart reset scope/origin or regenerated NPC loot");
                        const std::span<const char> savedSpan(reinterpret_cast<const char*>(saved.data()), saved.size());
                        const auto scriptImage = readActorCampaign(savedSpan).personalScripts;
                        auto futureOrigin = policy->restore(scriptImage);
                        ++futureOrigin[0].encounterLife;
                        ++futureOrigin[0].last.sourceLife;
                        ++futureOrigin[0].npcs.front().life;
                        const auto corrupt = replaceActorCampaignPersonalScripts(savedSpan, policy->encode(futureOrigin));
                        bool rejectedOrigin = false;
                        try { InventoryHost invalidHost(descriptor, manifest, *restoredRegistry, *crypto,
                            std::as_bytes(std::span(corrupt))); }
                        catch (const std::exception& error)
                        {
                            const std::string_view msg(error.what());
                            rejectedOrigin = msg.find("Encounter origin") != std::string_view::npos
                                || msg.find("Story source receipt") != std::string_view::npos;
                        }
                        require(rejectedOrigin && image(restored) == saved,
                            "Recovery accepted a future private NPC origin or installed partial state");
                        verifyView(restored, nullptr, 5, true, false);
                        if (storyRelocation)
                        {
                            auto invalidPose = policy->restore(scriptImage);
                            invalidPose[0].relocation->position[2] = -32;
                            const auto invalidImage = replaceActorCampaignPersonalScripts(savedSpan, policy->encode(invalidPose));
                            bool rejectedGeometry = false;
                            try { InventoryHost invalidHost(descriptor, manifest, *restoredRegistry, *crypto,
                                std::as_bytes(std::span(invalidImage))); }
                            catch (const std::exception& error)
                            { rejectedGeometry = std::string_view(error.what()).find("relocation overlaps") != std::string_view::npos; }
                            require(rejectedGeometry && image(restored) == saved, "Recovery installed an obstructed pose/partial state");
                        }
                        auto duplicate = prepare(restored, 6, 1, 101, request);
                        const auto quiet = restored.projectPersonalDialogue(authority, id<SessionId>(1),
                            id<ServerTick>(6), id<CanonicalRevision>(6), duplicate.get());
                        require(duplicate && quiet[0].response.empty() && quiet[0].messages.empty(),
                            "Scoped restart replayed output or required removed speaker");
                        require(duplicate->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed, "Scoped duplicate tick failed");
                        if (storyReturn)
                        {
                            require(policy->encounters(), "Canonical story return admission absent");
                            const auto beforeReturn = image(restored);
                            const auto returnTick = [&](InventoryService& owner) {
                                const auto* session = authority.findActiveSession(id<SessionId>(1));
                                const auto* player = authority.findPlayer(session->playerId());
                                const std::array controls{ServerCommandProposal(session->sessionId(), session->sessionGeneration(),
                                    id<CommandSequence>(303), id<CommandId>(303), id<CanonicalRevision>(6),
                                    EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()),
                                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(7), id<LocomotionInputSequence>(303),
                                        LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0), {}, {},
                                            PlayerMovementControls{})))};
                                return owner.prepareNativePlayerTick(authority, id<ServerTick>(7), 1.f / 30, {}, &world, {}, controls);
                            };
                            const auto moveAlice = [&](double x, uint64_t epoch, double yOffset = 0, double zOffset = 0) {
                                auto values = std::vector(authority.players().begin(), authority.players().end());
                                const auto& p = values[0];
                                values[0] = CanonicalPlayerEntityState(p.playerId(), p.entityId(), p.appearanceId(),
                                    Transform(p.transform().cell(), Position3(int64_t(x * 1024),
                                        int64_t((scene.mPosition[1] + yOffset) * 1024), int64_t((scene.mPosition[2] + zOffset) * 1024)),
                                        p.transform().orientation()), LinearVelocity3(0, 0, 0), p.entityRevision(),
                                    id<AuthorityEpoch>(epoch), id<ServerTick>(6));
                                authority = std::get<CanonicalServerState>(createCanonicalServerState(values, authority.activeSessions()));
                            };
                            moveAlice(scene.mPosition[0] + (storyRelocation ? -180 : 180), 2);
                            auto near = returnTick(restored);
                            require(near && restored.physicalScope(id<PlayerId>(1), near.get()) != 1,
                                "Return occurred inside the NPC separation boundary");
                            if (storyRelocation)
                            {
                                moveAlice(scopes[0].relocation->position[0] + 180, 3);
                                auto destinationNear = returnTick(restored);
                                require(destinationNear && restored.physicalScope(id<PlayerId>(1), destinationNear.get()) != 1,
                                    "Return occurred clear of origin but inside private destination hull boundary");
                            }
                            const double returnYOffset = storyRelocation ? 200 : 0;
                            moveAlice(scene.mPosition[0] + 400, 4, returnYOffset, 128);
                            auto airborneReturn = returnTick(restored);
                            require(airborneReturn && restored.physicalScope(id<PlayerId>(1), airborneReturn.get()) != 1,
                                "Airborne character returned before grounding");
                            moveAlice(scene.mPosition[0] + 400, 4, returnYOffset);
                            const auto separatedPlayers = authority;
                            auto adjacentPlayers = std::vector(authority.players().begin(), authority.players().end());
                            const auto& peer = adjacentPlayers[1];
                            adjacentPlayers[1] = CanonicalPlayerEntityState(peer.playerId(), peer.entityId(), peer.appearanceId(),
                                Transform(peer.transform().cell(), Position3(int64_t((scene.mPosition[0] + 336) * 1024),
                                    int64_t((scene.mPosition[1] + returnYOffset) * 1024), int64_t(scene.mPosition[2] * 1024)),
                                    peer.transform().orientation()), LinearVelocity3(0, 0, 0), peer.entityRevision(),
                                id<AuthorityEpoch>(2), id<ServerTick>(6));
                            authority = std::get<CanonicalServerState>(createCanonicalServerState(adjacentPlayers, authority.activeSessions()));
                            auto adjacent = returnTick(restored);
                            require(adjacent && restored.physicalScope(id<PlayerId>(1), adjacent.get()) != 1,
                                "Return overlapped a previously hidden shared peer hull");
                            authority = separatedPlayers;
                            const auto offlinePlayers = std::get<CanonicalServerState>(createCanonicalServerState(authority.players(), {}));
                            auto offlineReturn = restored.prepareNativePlayerTick(offlinePlayers, id<ServerTick>(7),
                                1.f / 30, {}, &world, {}, {});
                            require(offlineReturn && restored.physicalScope(id<PlayerId>(1), offlineReturn.get()) != 1,
                                "Offline character returned without an authenticated body");
                            auto release = [&] { return returnTick(restored); };
                            auto rejectedReturn = release();
                            if (rejectedReturn && restored.physicalScope(id<PlayerId>(1), rejectedReturn.get()) != 1)
                                for (const auto& motion : rejectedReturn->playerMotions())
                                    std::cerr << "return candidate player=" << motion.player.value()
                                        << " position=" << motion.root.position().x() / 1024. << ','
                                        << motion.root.position().y() / 1024. << ',' << motion.root.position().z() / 1024.
                                        << " grounded=" << motion.physics.grounded << " blocked=" << motion.physics.blocked << '\n';
                            require(rejectedReturn && restored.physicalScope(id<PlayerId>(1), rejectedReturn.get()) == 1
                                && restored.physicalScope(id<PlayerId>(1)) != 1,
                                "Return did not stage detached shared occupancy");
                            verifyView(restored, rejectedReturn.get(), 7, false, false);
                            require(rejectedReturn->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                                == CanonicalDurabilityResult::Rejected && image(restored) == beforeReturn,
                                "Rejected return leaked occupancy/progression/collision");
                            auto returnCommit = release();
                            std::vector<std::byte> returnImage;
                            require(returnCommit && returnCommit->commit([&](auto bytes) {
                                returnImage.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Committed;
                            }) == CanonicalDurabilityResult::Committed, "Return did not commit");
                            auto returnedStories = state(restored);
                            auto expected = returnedStories; expected[0] = scopes[0]; expected[0].encounterReturned = true;
                            expected[0].encounterEnabled = storyEnable;
                            if (storyRelocation)
                            {
                                // Canonical runtime schedules active relocated encounters until return.
                                require(returnedStories[0].scheduledTick >= scopes[0].scheduledTick
                                    && returnedStories[0].last.character == scopes[0].last.character
                                    && returnedStories[0].last.story == scopes[0].last.story
                                    && returnedStories[0].last.physicalScope == scopes[0].last.physicalScope
                                    && returnedStories[0].last.sourceReference == scopes[0].last.sourceReference
                                    && returnedStories[0].last.sourceLife == scopes[0].last.sourceLife
                                    && returnedStories[0].last.invocation >= scopes[0].last.invocation,
                                    "Relocated encounter return drifted context identity");
                                require(returnedStories[0].clockTicks >= scopes[0].clockTicks, "Relocated story clock regressed");
                                expected[0].scheduledTick = returnedStories[0].scheduledTick;
                                expected[0].clockTicks = returnedStories[0].clockTicks;
                                expected[0].last = returnedStories[0].last;
                                expected[0].playerItems = returnedStories[0].playerItems;
                            }
                            // Other banks may schedule after rejoining; the terminal bank is frozen.
                            require(policy->encode(returnedStories) == policy->encode(expected)
                                && returnedStories[1].dialogueRevision == 0 && !returnedStories[1].encounterLife,
                                "Return changed the completed story or unfinished opportunity");
                            if (storyRelocation)
                            {
                                require(returnedStories[0].relocation == scopes[0].relocation
                                    && !returnedStories[0].encounterEnabled
                                    && !PersonalScripts::relocation(returnedStories, 1),
                                    "Return moved the private destination home or left its hull active");
                                const auto returnedCampaign = readActorCampaign(
                                    {reinterpret_cast<const char*>(returnImage.data()), returnImage.size()});
                                auto& returnedRoom = *restored.characterBinding().mNavigatingActor;
                                const auto destinationHit = returnedRoom.projectileContact({155, -32, 65}, {245, -32, 65});
                                require(std::ranges::equal(afterCampaign.inventory, returnedCampaign.inventory)
                                    && returnedCampaign.life->generation == afterCampaign.life->generation
                                    && returnedCampaign.combat->actors[2] == afterCampaign.combat->actors[2]
                                    && returnedRoom.snapshot().mPosition == npc.mPosition
                                    && returnedRoom.projectileContact(from, to)->actor == request.speaker
                                    && (!destinationHit || destinationHit->actor != request.speaker),
                                    "Return changed B's public source/inventory/resources/life/collision");
                            }
                            verifyView(restored, nullptr, 7, false, false);
                            if (storyEnable)
                            {
                                require(returnedStories[0].encounterEnabled && !returnedStories[1].encounterEnabled,
                                    "Enable restored another character's source");
                                const auto restoredNpc = room.projectileContact(from, to);
                                require(restoredNpc && restoredNpc->actor == request.speaker,
                                    "Enabled source lost its stock Bullet collision");
                                const auto restoredCampaign = readActorCampaign(
                                    {reinterpret_cast<const char*>(returnImage.data()), returnImage.size()});
                                require(std::ranges::equal(afterCampaign.inventory, restoredCampaign.inventory)
                                    && restoredCampaign.life->generation == afterCampaign.life->generation
                                    && restoredCampaign.combat->actors[2] == afterCampaign.combat->actors[2],
                                    "Enable renewed public inventory/resources/life");
                            }
                            auto freshReturn = request; freshReturn.revision = 1;
                            std::unique_ptr<PreparedNativeInventory> blocked;
                            require(!restored.appendDialogueIntent(authority, proposal(1, 102, freshReturn), blocked, &world),
                                "Returned character reopened its completed story");
                            InventoryHost returnRestart(descriptor, manifest, *restoredRegistry, *crypto, returnImage);
                            auto& returnedOwner = dynamic_cast<InventoryService&>(returnRestart.service());
                            require(image(returnedOwner) == returnImage && returnedOwner.physicalScope(id<PlayerId>(1)) == 1,
                                "Restart lost shared occupancy or regenerated the dormant outcome");
                            verifyView(returnedOwner, nullptr, 7, false, false);
                            auto duplicateReturn = prepare(returnedOwner, 8, 1, 101, request);
                            const auto quietReturn = returnedOwner.projectPersonalDialogue(authority, id<SessionId>(1),
                                id<ServerTick>(8), id<CanonicalRevision>(8), duplicateReturn.get());
                            require(duplicateReturn && quietReturn[0].response.empty() && quietReturn[0].messages.empty(),
                                "Return recovery replayed completion notifications");
                            auto bobReturn = prepare(returnedOwner, 8, 2, 101, request);
                            require(bobReturn && returnedOwner.physicalScope(id<PlayerId>(2), bobReturn.get()) != 1,
                                "B lost its opportunity after A rejoined shared exploration");
                            InventoryHost privatePeers(descriptor, manifest, *restoredRegistry, *crypto, beforeReturn);
                            auto& privateOwner = dynamic_cast<InventoryService&>(privatePeers.service());
                            auto privateBob = prepare(privateOwner, 7, 2, 101, request);
                            require(privateBob && privateBob->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                                == CanonicalDurabilityResult::Committed, "Second private outcome did not commit");
                            authority = std::get<CanonicalServerState>(createCanonicalServerState(adjacentPlayers, authority.activeSessions()));
                            std::vector<ServerCommandProposal> privateControls;
                            for (const auto& session : authority.activeSessions())
                            {
                                const auto* player = authority.findPlayer(session.playerId());
                                privateControls.emplace_back(session.sessionId(), session.sessionGeneration(),
                                    id<CommandSequence>(304), id<CommandId>(304), id<CanonicalRevision>(7),
                                    EntityPrecondition(player->entityId(), player->entityRevision(), player->authorityEpoch()),
                                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(8), id<LocomotionInputSequence>(304),
                                        LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0), {}, {},
                                            PlayerMovementControls{})));
                            }
                            auto privateReturn = privateOwner.prepareNativePlayerTick(authority, id<ServerTick>(8),
                                1.f / 30, {}, &world, {}, privateControls);
                            require(privateReturn && privateOwner.physicalScope(id<PlayerId>(1), privateReturn.get()) == 1
                                && privateOwner.physicalScope(id<PlayerId>(2), privateReturn.get()) != 1,
                                "Private peers obstructed return or simultaneous returns overlapped shared hulls");
                            authority = separatedPlayers;
                            InventoryHost uncertainStart(descriptor, manifest, *restoredRegistry, *crypto, beforeReturn);
                            auto& uncertainOwner = dynamic_cast<InventoryService&>(uncertainStart.service());
                            auto uncertainReturn = returnTick(uncertainOwner);
                            std::vector<std::byte> uncertainImage;
                            require(uncertainReturn && uncertainOwner.physicalScope(id<PlayerId>(1), uncertainReturn.get()) == 1
                                && uncertainReturn->commit([&](auto bytes) {
                                    uncertainImage.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Failed;
                                }) == CanonicalDurabilityResult::Failed && uncertainOwner.inventoryImage().empty(),
                                "Uncertain return did not close authority");
                            InventoryHost uncertainRestart(descriptor, manifest, *restoredRegistry, *crypto, uncertainImage);
                            auto& exactReturn = dynamic_cast<InventoryService&>(uncertainRestart.service());
                            require(image(exactReturn) == uncertainImage && exactReturn.physicalScope(id<PlayerId>(1)) == 1,
                                "Uncertain return did not recover the exact durable boundary");
                            std::cout << "story return: grounded separated boundary; shared peer/NPC views; immutable terminal story; "
                                "atomic rejected writes, silent exact restart and B's independent opportunity\n";
                            return;
                        }
                        auto bob = prepare(restored, 7, 2, 101, request);
                        require(bool(bob), "B's opportunity was consumed by A");
                        verifyView(restored, bob.get(), 7, true, true);
                        std::vector<std::byte> uncertain;
                        require(bob->commit([&](auto bytes) {
                            uncertain.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Failed;
                        }) == CanonicalDurabilityResult::Failed && restored.inventoryImage().empty(),
                            "Uncertain scope write did not close authority");
                        InventoryHost recovered(descriptor, manifest, *restoredRegistry, *crypto, uncertain);
                        auto& both = dynamic_cast<InventoryService&>(recovered.service());
                        require(image(both) == uncertain && both.physicalScope(id<PlayerId>(1)) != both.physicalScope(id<PlayerId>(2)),
                            "Uncertain restart merged or reset scopes");
                        verifyView(both, nullptr, 7, true, true);
                        auto next = both.prepareNativePlayerTick(authority, id<ServerTick>(8), 1.f / 30, {}, &world, {}, {});
                        require(next && next->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed, "Two terminal scopes could not advance independent physics");
                        std::cout << "story encounter host: A's stock Disable preserves B's source/life/inventory/opportunity; "
                            "scope-bound visibility/collision/combat and peer separation; rejected/uncertain writes, "
                            "duplicate suppression and silent exact restart\n";
                        return;
                    }
                    const auto before = image(service);
                    const auto npcRecord = ESM::RefId::stringRefId("npc_door_actor");
                    const auto baseDisposition = source.store().get<ESM::NPC>().find(npcRecord)->mNpdt.mDisposition;
                    const auto checkNpcs = [&](const auto& owner, int aliceDelta, int bobDelta) {
                        if (!dialogueNpc) return;
                        const auto values = state(owner);
                        require(values.size() == 4 && std::ranges::all_of(values,
                            [](const auto& value) { return value.last.story == 91 || value.npcs.empty(); }),
                            "NPC result crossed another story");
                        for (const auto [character, delta] : {std::pair{1u, aliceDelta}, {2u, bobDelta}})
                        {
                            const auto story = std::ranges::find_if(values, [&](const auto& value) {
                                return value.last.character == character && value.last.story == 91; });
                            require(story != values.end(), "NPC character/story missing from host image");
                            const auto& npcs = story->npcs;
                            require(delta ? npcs.size() == 1 && npcs.front().reference == request.speaker
                                && npcs.front().life == request.life && npcs.front().record == npcRecord
                                && npcs.front().disposition == baseDisposition + delta : npcs.empty(),
                                "NPC state crossed character or lost source/disposition");
                        }
                    };
                    checkNpcs(service, 0, 0);
                    const auto expectedResponse = [&](size_t index) {
                        std::string className = "Scholar";
                        if (!index)
                            for (const auto& value : source.store().get<ESM::Class>())
                                if (*characterRecordId(value.mId.getRefIdString()) == cls->id.value()) className = value.mName;
                        return (dialogueDisposition ? std::string(index ? "Low disposition. " : "High disposition. ") : "")
                            + "A private passage for " + completed[index].name() + "|" + className
                            + "|NPC Door Contact Test|" + std::to_string(state(service)[index * 2].runtime.runtime.globals.front().mValue.getInteger())
                            + "|" + std::to_string(index ? (dialogueDisposition ? 100000 : 29) : 11) + ".";
                    };
                    const auto checkJournal = [&](const auto& view, size_t index) {
                        if (!dialogueJournal) return;
                        auto text = expectedResponse(index);
                        text.replace(0, std::string("A private passage for ").size(), "Journal for ");
                        const auto marker = "|" + std::to_string(state(service)[index * 2].runtime.runtime.globals.front().mValue.getInteger()) + "|";
                        const auto offset = text.find(marker);
                        require(offset != std::string::npos, "Journal fixture global marker absent");
                        text.replace(offset, marker.size(), "|" + std::to_string(
                            state(service)[index * 2].runtime.runtime.globals.front().mValue.getInteger() + 1) + "|");
                        require(view.entries.size() == 1 && view.entries[0].text == text
                            && view.entries[0].day == 42 && view.entries[0].month == 0 && view.entries[0].dayOfMonth == 1,
                            "Host journal lost private expansion, result-time global or authoritative calendar");
                    };
                    if (dialogueJournal)
                    {
                        std::unique_ptr<PreparedNativeInventory> missingClock;
                        require(!native.appendDialogueIntent(authority, proposal(1, 101, request), missingClock)
                            && !missingClock && image(service) == before, "Missing host calendar mutated journal candidate");
                    }
                    auto idle = native.prepareNativePlayerTick(
                        authority, id<ServerTick>(5), 1.f / 30, nullptr, &world, {}, {});
                    const auto idleViews = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), idle.get());
                    require(idle && idleViews.size() == 2 && idleViews[0].revision == 0,
                        "Ordinary live tick lost initial personal dialogue baselines");
                    std::vector<std::byte> idleImage;
                    if (dialogueNpc)
                        require(idle->commit([&](auto bytes) {
                            idleImage.assign(bytes.begin(), bytes.end());
                            return CanonicalDurabilityResult::Rejected;
                        }) == CanonicalDurabilityResult::Rejected, "NPC control tick did not roll back");
                    auto candidate = prepare(native, 5, 1, 101, request);
                    auto alice = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), candidate.get());
                    auto bob = service.projectPersonalDialogue(
                        authority, id<SessionId>(2), id<ServerTick>(5), id<CanonicalRevision>(5), candidate.get());
                    if (dialogueDisposition && !alice.empty() && alice[0].response != expectedResponse(0))
                        std::cerr << "Disposition branch actual: " << alice[0].response
                                  << " expected: " << expectedResponse(0) << '\n';
                    require(alice.size() == 2 && alice[0].response == expectedResponse(0)
                            && alice[0].choices.size() == 1 && alice[0].quests[0].index == 10 && alice[1].revision == 0
                            && bob.size() == 2 && bob[0].revision == 0 && bob[0].response.empty(),
                        "Personal output crossed clients/stories");
                    checkJournal(alice[0], 0);
                    require(candidate->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                                == CanonicalDurabilityResult::Rejected
                            && image(service) == before,
                        "Rejected durability leaked dialogue/gameplay");
                    const auto rejectedView = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5));
                    require(rejectedView[0].response.empty() && rejectedView[0].choices.empty(),
                        "Rejected durability installed expanded response or choices");
                    require(rejectedView[0].entries.empty(), "Rejected durability installed journal text/date");
                    checkNpcs(service, 0, 0);
                    candidate = prepare(native, 5, 1, 101, request);
                    // A second client joins the same detached gameplay transaction.
                    auto& detached = dynamic_cast<InventoryService&>(service);
                    std::unique_ptr<PreparedNativeInventory> paired;
                    require(detached.appendDialogueIntent(authority, proposal(1, 101, request), paired, &world)
                            && detached.appendDialogueIntent(authority, proposal(2, 101, request), paired, &world),
                        "Two-client paired intent admission failed");
                    paired = detached.prepareNativePlayerTick(
                        authority, id<ServerTick>(5), 1.f / 30, std::move(paired), &world, {}, {});
                    const auto pairedAlice = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), paired.get());
                    const auto pairedBob = service.projectPersonalDialogue(
                        authority, id<SessionId>(2), id<ServerTick>(5), id<CanonicalRevision>(5), paired.get());
                    if (dialogueDisposition && pairedBob[0].response != expectedResponse(1))
                        std::cerr << "Disposition paired branch actual: " << pairedBob[0].response
                                  << " expected: " << expectedResponse(1) << '\n';
                    require(pairedAlice[0].response == expectedResponse(0) && pairedBob[0].response == expectedResponse(1)
                        && pairedAlice[0].response != pairedBob[0].response,
                        "Paired substitutions shared character/class/bounty/global context");
                    checkJournal(pairedAlice[0], 0); checkJournal(pairedBob[0], 1);
                    require(paired && paired->commit([](auto) {
                        return CanonicalDurabilityResult::Committed;
                    }) == CanonicalDurabilityResult::Committed,
                        "Paired dialogue durability failed");
                    checkNpcs(service, 17, 17);
                    if (dialogueNpc)
                    {
                        const auto committed = image(service);
                        const auto original = readActorCampaign({reinterpret_cast<const char*>(idleImage.data()), idleImage.size()});
                        const auto after = readActorCampaign({reinterpret_cast<const char*>(committed.data()), committed.size()});
                        require(std::ranges::equal(original.inventory, after.inventory)
                            && original.life->generation == after.life->generation
                            && original.combat->actors[2] == after.combat->actors[2],
                            "NPC relationship result changed public inventory/life/combat resources");
                    }
                    require(candidate->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Rejected,
                        "Stale dialogue replaced paired commit");
                    auto saved = image(service);
                    auto baseline = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5));
                    require(baseline[0].revision == 1 && baseline[0].response.empty() && baseline[0].messages.empty()
                            && baseline[0].choices.size() == 1,
                        "Reconnect replayed output/lost choices");
                    require(baseline[0].entries == pairedAlice[0].entries, "Silent baseline lost committed journal text/date");
                    auto resumedSessions
                        = std::vector(authority.activeSessions().begin(), authority.activeSessions().end());
                    const auto& originalSession = resumedSessions.front();
                    resumedSessions.front() = std::get<CanonicalSessionProgress>(createCanonicalSessionProgress(
                        originalSession.sessionId(), id<SessionGeneration>(2), originalSession.playerId(),
                        originalSession.entityId(), originalSession.highestContiguousFinalizedCommand(),
                        originalSession.finalizedCommandHistory()));
                    const auto resumedAuthority = std::get<CanonicalServerState>(
                        createCanonicalServerState(authority.players(), resumedSessions));
                    const auto resumedView = service.projectPersonalDialogue(
                        resumedAuthority, id<SessionId>(1), id<ServerTick>(6), id<CanonicalRevision>(6));
                    require(resumedView[0].targetSessionGeneration == id<SessionGeneration>(2)
                            && resumedView[0].response.empty() && resumedView[0].choices.size() == 1
                            && image(service) == saved,
                        "Reconnect generation replayed/changed personal state");
                    auto duplicate = prepare(native, 6, 1, 101, request);
                    auto replay = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(6), id<CanonicalRevision>(6), duplicate.get());
                    require(
                        replay[0].revision == 1 && replay[0].response.empty(), "Duplicate executed dialogue results");
                    require(duplicate->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Committed,
                        "Silent duplicate could not commit tick");
                    checkNpcs(service, 17, 17);
                    std::unique_ptr<PreparedNativeInventory> invalid;
                    auto forged = request;
                    forged.life++;
                    require(!native.appendDialogueIntent(authority, proposal(1, 102, forged), invalid, &world),
                        "Stale speaker life admitted");
                    forged = request;
                    forged.story = 93;
                    require(!native.appendDialogueIntent(authority, proposal(1, 102, forged), invalid, &world),
                        "Unowned story admitted");
                    forged = request;
                    forged.topic = "followup_p82";
                    forged.revision = 1;
                    const auto intact = image(service);
                    require(!native.appendDialogueIntent(authority, proposal(1, 102, forged), invalid, &world) && !invalid
                            && image(service) == intact,
                        "Late result rejection leaked locals/journal/presentation");
                    checkNpcs(service, 17, 17);
                    request.revision = 1;
                    request.choice = 7;
                    if (dialogueJournal)
                    {
                        worldTime.daysPassed = 43; worldTime.day = 2;
                        world = CanonicalWorldState::initial(worldTime, GlobalVariableCatalog::create({}).value(),
                            QuestJournalCatalog::create(testContentManifestId(), {}, {}).value(),
                            FactionDialogueCatalog::create(testContentManifestId(), {}, {}).value()).value();
                    }
                    auto choice = prepare(native, 7, 1, 102, request);
                    auto output = service.projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(7), id<CanonicalRevision>(7), choice.get());
                    require(output[0].response == "Passage complete for " + completed[0].name() + "." && output[0].quests[0].finished
                            && output[0].choices.empty(),
                        "Choice result/progression did not stage");
                    if (dialogueJournal)
                        require(output[0].entries.size() == 2 && output[0].entries[0] == pairedAlice[0].entries[0]
                            && output[0].entries[1].text == "Finished for " + completed[0].name() + "."
                            && output[0].entries[1].day == 43 && output[0].entries[1].dayOfMonth == 2,
                            "Choice journal changed prior text/date or used invocation time");
                    require(choice->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                            == CanonicalDurabilityResult::Rejected,
                        "Choice rollback failed");
                    checkNpcs(service, 17, 17);
                    saved = image(service);
                    auto established = records;
                    for (size_t i = 0; i < 2; ++i)
                    {
                        established[i].characterProfile = completed[i];
                        established[i].savedPlayer = authority.players()[i];
                    }
                    auto restoredRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                        PlayerIdentityRegistry::create(*crypto, storage, established));
                    InventoryHost restart(descriptor, manifest, *restoredRegistry, *crypto, saved);
                    auto& restored = dynamic_cast<InventoryService&>(restart.service());
                    require(image(restart.service()) == saved, "Exact restart changed personal/gameplay state");
                    checkNpcs(restart.service(), 17, 17);
                    if (dialogueNpc)
                    {
                        const std::span<const char> savedSpan(reinterpret_cast<const char*>(saved.data()), saved.size());
                        const auto scriptImage = readActorCampaign(savedSpan).personalScripts;
                        for (int fault = 0; fault < 3; ++fault)
                        {
                            auto invalidState = policy->restore(scriptImage);
                            auto& npc = invalidState[0].npcs.front();
                            if (fault == 0) ++npc.life;
                            if (fault == 1)
                            {
                                npc.reference = UINT64_MAX;
                                invalidState[0].talkedSpeakers.push_back(npc.reference);
                            }
                            if (fault == 2) npc.record = ESM::RefId::stringRefId("player");
                            const auto corrupt = replaceActorCampaignPersonalScripts(savedSpan, policy->encode(invalidState));
                            bool rejected = false;
                            try { InventoryHost invalidHost(descriptor, manifest, *restoredRegistry, *crypto,
                                std::as_bytes(std::span(corrupt))); }
                            catch (const std::exception& error)
                            { rejected = std::string_view(error.what()).find("Story NPC") != std::string_view::npos; }
                            require(rejected && image(restart.service()) == saved,
                                "Invalid NPC recovery installed state or missed source record/life/placement validation");
                        }
                    }
                    const auto restoredView = restart.service().projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(7), id<CanonicalRevision>(7));
                    require(restoredView[0].response.empty() && restoredView[0].messages.empty() && restoredView[0].choices.size() == 1,
                        "Exact restart replayed expanded response or lost pending choice");
                    require(restoredView[0].entries == baseline[0].entries, "Exact restart changed journal text/date");
                    choice = prepare(restored, 7, 1, 102, request);
                    std::vector<std::byte> uncertain;
                    require(choice->commit([&](auto bytes) {
                        uncertain.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Failed;
                    }) == CanonicalDurabilityResult::Failed
                            && restart.service().inventoryImage().empty(),
                        "Uncertain durability did not close authority");
                    InventoryHost newRestart(descriptor, manifest, *restoredRegistry, *crypto, uncertain);
                    auto& resumed = dynamic_cast<InventoryService&>(newRestart.service());
                    auto again = prepare(resumed, 8, 1, 102, request);
                    auto quiet = newRestart.service().projectPersonalDialogue(
                        authority, id<SessionId>(1), id<ServerTick>(8), id<CanonicalRevision>(8), again.get());
                    require(image(newRestart.service()) == uncertain && quiet[0].revision == 2
                            && quiet[0].response.empty() && quiet[0].quests[0].finished,
                        "Uncertain restart repeated choice output/progression");
                    require(quiet[0].entries == output[0].entries, "Uncertain recovery changed durable journal text/date");
                    checkNpcs(newRestart.service(), 8, 17);
                    auto independent = newRestart.service().projectPersonalDialogue(
                        authority, id<SessionId>(2), id<ServerTick>(8), id<CanonicalRevision>(8));
                    require(independent[0].revision == 1 && !independent[0].quests[0].finished
                            && independent[0].choices.size() == 1,
                        "Restart merged clients' progression");
                    std::cout << "dialogue intent host: authenticated character/story and speaker-life/reach; paired "
                                 "private character/class/cell/global/bounty substitutions and disposition branches; rejected/stale durability; late result rollback; retry; duplicate "
                                 "suppression; silent reconnect and exact/uncertain restart\n";
                    if (dialogueNpc) std::cout << "story NPC host: paired ModDisposition joins gameplay/banks/progression; "
                        "durability and late result rollback, unchanged foreign stories, exact/uncertain NPC restoration\n";
                    return;
                }
                if (personalDialogue)
                {
                    require(policy->dialogues(), "V84 did not admit dialogue policy");
                    const auto ref = [](std::string_view name) { return ESM::RefId::stringRefId(name); };
                    MWWorld::ManualRef speaker(source.store(), ref("speaker_r29"));
                    struct Resolver final : MWScript::ReferenceResolver
                    {
                        MWScript::ExecutionContext expected;
                        MWWorld::Ptr actor;
                        bool unavailable = false;
                        MWWorld::Ptr resolve(const MWScript::ExecutionContext& execution, const ESM::RefId& id, bool) const override
                        {
                            require(execution == expected && execution.sourceReference == 79 && execution.sourceLife == 2,
                                "Host dialogue source/context changed");
                            if (unavailable) throw MWScript::ScriptContextUnavailable();
                            require(id.empty(), "Host dialogue resolved an unadmitted reference");
                            return actor;
                        }
                    } resolver;
                    resolver.actor = speaker.getPtr();
                    const PersonalScripts::DialogueCall call{ref("passage_k61"), -1, 50, false, "NPC Door Contact Test"};
                    const auto progress = [&](const auto& owner, std::array<int, 4> expected) {
                        const auto values = state(owner); require(values.size() == expected.size(), "Host dialogue instances changed");
                        for (size_t i = 0; i < values.size(); ++i)
                        {
                            const auto& value = values[i];
                            require(value.runtime.runtime.globals.front().mValue.getInteger() == expected[i]
                                && value.runtime.runtime.script.mLocals.mVariables[1].second.getInteger() == expected[i]
                                && value.members[0].runtime.script.mLocals.mVariables[1].second.getInteger() == expected[i] * 3,
                                "Dialogue bank/global effects crossed character/story");
                            require(value.dialogue.quests.size() == size_t(expected[i] != 0)
                                && value.dialogue.entries.size() == size_t(expected[i] != 0)
                                && value.dialogue.topics.size() == size_t(expected[i] != 0), "Dialogue journal/topic isolation differs");
                            if (expected[i]) require(value.dialogue.quests.front().mState == 10
                                && value.dialogue.topics.front() == ref("followup_p82"), "Committed progression differs");
                        }
                    };
                    progress(service, {0, 0, 0, 0});
                    const auto before = image(service);
                    service.synchronizeCells(authority);
                    auto candidate = native.prepareNativePlayerTick(authority, id<ServerTick>(5), 1.f/30, {}, &world, {}, {});
                    auto stale = native.prepareNativePlayerTick(authority, id<ServerTick>(5), 1.f/30, {}, &world, {}, {});
                    const auto scheduled = policy->prepareScheduled(state(service), 5, std::array<uint64_t, 2>{1, 2}, source.store(), resolver);
                    require(scheduled.result.executed, "Dialogue host scheduler did not stage occurrence");
                    auto execution = scheduled.state[0].last; ++execution.invocation;
                    execution.sourceReference = 79; execution.sourceLife = 2; execution.causalEvent = 901;
                    resolver.expected = execution;
                    auto result = native.stagePersonalDialogue(*candidate, execution, call, resolver);
                    require(result.executed && result.outcome == SharedWorldScript::Outcome::Committed
                        && result.presentation.empty(), "Host dialogue result did not stage");
                    require(!native.stagePersonalDialogue(*candidate, execution, call, resolver).executed,
                        "Same transaction replay executed dialogue");
                    auto other = scheduled.state[1].last; ++other.invocation;
                    other.sourceReference = 79; other.sourceLife = 2; other.causalEvent = 901;
                    resolver.expected = other;
                    require(native.stagePersonalDialogue(*candidate, other, call, resolver).executed,
                        "Second character dialogue did not execute independently");
                    std::vector<std::byte> proposed, durable;
                    require(candidate->commit([&](auto bytes) { proposed.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                        && image(service) == before, "Rejected dialogue durability leaked gameplay/progression");
                    progress(service, {0, 0, 0, 0});
                    require(candidate->commit([&](auto bytes) { durable.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                        && durable == proposed && image(service) == durable, "Dialogue retry changed its coherent candidate");
                    progress(service, {1, 1, 0, 0});
                    require(stale->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Rejected,
                        "Stale dialogue transaction replaced progress");
                    const auto saved = image(service);
                    const auto persisted = state(service);
                    const auto replay = policy->prepareDialogue(persisted, execution, call.topic, call.choice, call.disposition,
                        call.talkedToPlayer, call.cellName, source.store(), resolver);
                    require(replay.result.outcome == SharedWorldScript::Outcome::Committed && !replay.result.executed,
                        "Durable dialogue replay did not remain silent");
                    for (bool wait : {false, true})
                    {
                        auto failed = native.prepareNativePlayerTick(authority, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                        auto next = persisted[0].last; next.invocation += 2; next.causalEvent = 902;
                        resolver.expected = next; resolver.unavailable = wait;
                        auto request = call; if (!wait) request.topic = ref("refusal_x5");
                        auto rejected = native.stagePersonalDialogue(*failed, next, request, resolver);
                        require(rejected.outcome == (wait ? SharedWorldScript::Outcome::Deferred : SharedWorldScript::Outcome::Rejected),
                            "Host dialogue failure classification differs");
                        bool persistedFailure = false;
                        require(failed->commit([&](auto) { persistedFailure = true; return CanonicalDurabilityResult::Committed; })
                            == CanonicalDurabilityResult::Rejected && !persistedFailure && image(service) == saved,
                            "Failed dialogue published gameplay or reached durability");
                    }
                    resolver.unavailable = false;
                    auto established = records;
                    for (size_t i = 0; i < 2; ++i)
                    { established[i].characterProfile = completed[i]; established[i].savedPlayer = authority.players()[i]; }
                    auto restoredRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, established));
                    InventoryHost restarted(descriptor, manifest, *restoredRegistry, *crypto, saved);
                    auto& restoredNative = dynamic_cast<InventoryService&>(restarted.service());
                    require(image(restarted.service()) == saved, "Exact dialogue restart changed gameplay/progression");
                    progress(restarted.service(), {1, 1, 0, 0});
                    restarted.service().synchronizeCells(authority);
                    auto uncertain = restoredNative.prepareNativePlayerTick(authority, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                    auto next = persisted[0].last; next.invocation += 2; next.causalEvent = 902;
                    resolver.expected = next;
                    require(restoredNative.stagePersonalDialogue(*uncertain, next, call, resolver).executed,
                        "Restart could not retry failed dialogue occurrence");
                    std::vector<std::byte> uncertainImage;
                    require(uncertain->commit([&](auto bytes) { uncertainImage.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Failed; }) == CanonicalDurabilityResult::Failed
                        && restarted.service().inventoryImage().empty(), "Uncertain dialogue durability did not close authority");
                    InventoryHost oldRestart(descriptor, manifest, *restoredRegistry, *crypto, saved);
                    progress(oldRestart.service(), {1, 1, 0, 0});
                    InventoryHost newRestart(descriptor, manifest, *restoredRegistry, *crypto, uncertainImage);
                    require(image(newRestart.service()) == uncertainImage, "Uncertain dialogue restart changed candidate");
                    progress(newRestart.service(), {2, 1, 0, 0});
                    const auto recovered = state(newRestart.service());
                    require(!policy->prepareDialogue(recovered, next, call.topic, call.choice, call.disposition,
                        call.talkedToPlayer, call.cellName, source.store(), resolver).result.executed,
                        "Uncertain new-state restart duplicated dialogue effects");
                    std::cout << "dialogue host: two-character/story isolation; gameplay+bank+journal+topics+receipt atomic; "
                        "late rejection/defer; durability rollback/retry/stale; exact/uncertain old/new recovery (trusted scoped speaker fixture)\n";
                    return;
                }
            }
            if (sharedScript)
            {
                const auto restoreScript = [&](const auto& owner) {
                    const auto saved = image(owner);
                    const auto campaign = readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()});
                    return native.characterBinding().mSharedScript->restore(campaign.sharedScript);
                };
                const auto calls = [&](const auto& owner) {
                    const auto state = restoreScript(owner);
                    require(state.runtime.script.mLocals.mVariables.size() == 1, "Shared script local absent");
                    const auto count = state.runtime.script.mLocals.mVariables.front().second.getInteger();
                    require(count == state.tick && state.runtime.globals.front().mValue.getInteger() == count,
                        "Shared invocation, locals and globals diverged");
                    return count;
                };
                require(calls(service) == 4, "Character installation replayed or skipped a shared occurrence");
                const auto before = image(service);
                auto rejected = native.prepareNativePlayerTick(authority, id<ServerTick>(5), 1.f/30, {}, &world, {}, {});
                auto stale = native.prepareNativePlayerTick(authority, id<ServerTick>(5), 1.f/30, {}, &world, {}, {});
                const auto a = native.projectSharedScript(rejected.get()), b = native.projectSharedScript(rejected.get());
                const auto aliceOutput = native.projectAmbient(authority, id<SessionId>(1), id<ServerTick>(5),
                    id<CanonicalRevision>(5), rejected.get());
                const auto bobOutput = native.projectAmbient(authority, id<SessionId>(2), id<ServerTick>(5),
                    id<CanonicalRevision>(5), rejected.get());
                require(aliceOutput && bobOutput && aliceOutput->messages == bobOutput->messages
                    && aliceOutput->invocation == 5 && bobOutput->invocation == 5
                    && aliceOutput->targetSessionId != bobOutput->targetSessionId
                    && !native.projectAmbient(offline, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), rejected.get())
                    && !native.projectAmbient(authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), nullptr),
                    "Ambient output replayed from baseline or changed with observer count");
                require(a && b && a->presentation == std::vector<std::string>{"The bell rings."}
                    && a->presentation == b->presentation && a->trace.executed > 0 && image(service) == before,
                    "Observer projection executed or leaked shared state");
                require(rejected->commit([](auto) { return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                    && image(service) == before && calls(service) == 4, "Rejected world commit leaked shared state");
                std::vector<std::byte> durable;
                require(rejected->commit([&](auto bytes) { durable.assign(bytes.begin(), bytes.end());
                    return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                    && calls(service) == 5 && image(service) == durable, "Shared retry lost composed physics/script state");
                require(!native.projectSharedScript(rejected.get())
                    && !native.projectAmbient(authority, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), rejected.get())
                    && stale->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Rejected
                    && calls(service) == 5, "Stale occurrence executed twice");
                service.synchronizeCells(offline);
                auto background = native.prepareNativePlayerTick(offline, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                require(background && background->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed && calls(service) == 6, "Observer-free world script stopped");
                service.synchronizeCells(authority);
                require(calls(service) == 6 && !native.projectSharedScript(nullptr), "Reentry executed a script");
                auto reentered = native.prepareNativePlayerTick(authority, id<ServerTick>(7), 1.f/30, {}, &world, {}, {});
                require(reentered && reentered->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed && calls(service) == 7, "Reentry tick changed invocation identity");
                const auto saved = image(service);
                auto establishedRecords = records;
                for (size_t i = 0; i < 2; ++i)
                {
                    establishedRecords[i].characterProfile = completed[i];
                    establishedRecords[i].savedPlayer = authority.players()[i];
                }
                auto established = std::get<std::unique_ptr<PlayerIdentityRegistry>>(
                    PlayerIdentityRegistry::create(*crypto, storage, establishedRecords));
                InventoryHost recovered(descriptor, manifest, *established, *crypto, saved);
                auto& resumed = dynamic_cast<InventoryService&>(recovered.service());
                require(image(resumed) == saved && calls(resumed) == 7, "Restart changed coherent shared image");
                for (int fault : {0, 1, 2})
                {
                    auto invalid = saved;
                    if (fault == 0) invalid.resize(15);
                    else if (fault == 1) invalid[0] ^= std::byte{1};
                    else invalid[CanonicalActorCampaignHeaderBytes - 24] ^= std::byte{0xff};
                    bool rejected = false;
                    try { resumed.recover(invalid, {}); }
                    catch (const std::exception&) { rejected = true; }
                    require(rejected && image(resumed) == saved && calls(resumed) == 7,
                        "Malformed script recovery mutated live gameplay");
                }
                resumed.synchronizeCells(authority);
                auto next = resumed.prepareNativePlayerTick(authority, id<ServerTick>(20), 1.f/30, {}, &world, {}, {});
                require(next && next->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed && calls(resumed) == 8, "Skipped world ticks duplicated invocation ordinals");
                auto uncertain = resumed.prepareNativePlayerTick(authority, id<ServerTick>(21), 1.f/30, {}, &world, {}, {});
                require(uncertain && uncertain->commit([&](auto bytes) { durable.assign(bytes.begin(), bytes.end());
                    return CanonicalDurabilityResult::Failed; }) == CanonicalDurabilityResult::Failed
                    && resumed.inventoryImage().empty(), "Uncertain shared write did not close gameplay");
                InventoryHost repaired(descriptor, manifest, *established, *crypto, durable);
                require(image(repaired.service()) == durable && calls(repaired.service()) == 9,
                    "Uncertain shared write lost the coherent durable outcome");

                std::ifstream input(descriptor);
                const std::string policy((std::istreambuf_iterator<char>(input)), {});
                const auto policyAt = policy.find("shared_script");
                require(policyAt != std::string::npos, "Shared script admission policy absent");
                for (const std::string option : {"shared_script \"ambient_pulse_83\" globals 17\n",
                        "shared_script \"ambient_pulse_83\" globals 2 \"ambient_counter_83\" \"ambient_counter_83\"\n",
                        "shared_script \"ambient_pulse_83\" globals 1 \"gamehour\"\n",
                        "shared_script \"missing_script\" globals 0\n",
                        "shared_script \"ambient_pulse_83\" globals 1 \"missing_global\"\n"})
                {
                    const auto bad = scratch / "invalid-script.txt";
                    { std::ofstream out(bad); out << policy.substr(0, policyAt) << option; }
                    bool rejected = false;
                    try { InventoryHost invalid(bad, manifest, *registry, *crypto, {}); }
                    catch (const std::exception&) { rejected = true; }
                    require(rejected, "Invalid shared ownership policy admitted");
                }
                auto stalledPolicy = policy;
                stalledPolicy.replace(stalledPolicy.find("ambient_pulse_83"), std::string("ambient_pulse_83").size(), "ambient_stall_83");
                const auto stalledDescriptor = scratch / "stalled-script.txt";
                { std::ofstream out(stalledDescriptor); out << stalledPolicy; }
                InventoryHost stalled(stalledDescriptor, manifest, *registry, *crypto, {});
                const auto stalledBefore = image(stalled.service());
                bool bounded = false;
                try { stalled.service().prepareNativeScheduledTick(authority, id<ServerTick>(1), 1.f/30, {}, &world, {}); }
                catch (const std::exception&) { bounded = true; }
                require(bounded && image(stalled.service()) == stalledBefore, "Runtime instruction rejection leaked host state");
                bool rebound = false;
                try { InventoryHost invalid(stalledDescriptor, manifest, *established, *crypto, saved); }
                catch (const std::exception&) { rebound = true; }
                require(rebound, "Different script source recovered an admitted campaign");
                auto oldPolicy = policy.substr(0, policyAt);
                const auto oldDescriptor = scratch / "v79-script-free.txt";
                { std::ofstream out(oldDescriptor); out << oldPolicy; }
                InventoryHost old(oldDescriptor, manifest, *registry, *crypto, {});
                const auto oldImage = image(old.service());
                const auto oldCampaign = readActorCampaign({reinterpret_cast<const char*>(oldImage.data()), oldImage.size()});
                require(oldCampaign.sharedScript.empty(), "V79 silently admitted scripts");
                InventoryHost oldRecovered(oldDescriptor, manifest, *registry, *crypto, oldImage);
                require(image(oldRecovered.service()) == oldImage, "V79 exact recovery changed");
                bool upgraded = false;
                try { InventoryHost invalid(descriptor, manifest, *registry, *crypto, oldImage); }
                catch (const std::exception&) { upgraded = true; }
                require(upgraded, "Old campaign silently gained a script writer");
                bool downgraded = false;
                try { InventoryHost invalid(oldDescriptor, manifest, *established, *crypto, saved); }
                catch (const std::exception&) { downgraded = true; }
                require(downgraded, "Script-bearing campaign silently lost its writer");
                std::cout << "shared host: one scheduler occurrence, two observers, rejection/retry/stale, offline/reentry, "
                    "physics+script restart, skipped ticks, uncertain recovery, bounds/ownership/source rejection, V79 preserved\n";
                return;
            }
            if (playerPhysics)
            {
                require(native.ownsPlayerPhysics(), "V79 did not own player physics");
                auto placed = std::vector(authority.players().begin(), authority.players().end());
                for (size_t i = 0; i < 2; ++i)
                    placed[i] = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(placed[i], id<ServerTick>(4),
                        Transform(placed[i].transform().cell(), Position3((i ? 350 : -350) * 1024, -400 * 1024, 1024),
                            placed[i].transform().orientation()), LinearVelocity3(0, 0, 0)));
                auto movingPlayers = std::get<CanonicalServerState>(createCanonicalServerState(placed, authority.activeSessions()));
                const auto input = [&](size_t i, int right) {
                    const auto& player = movingPlayers.players()[i];
                    return ServerCommandProposal(id<SessionId>(i + 1), SessionGeneration::initial(),
                        CommandSequence::initial(), id<CommandId>(i + 1), CanonicalRevision::initial(),
                        EntityPrecondition(player.entityId(), player.entityRevision(), player.authorityEpoch()),
                        PlayerLocomotionCommandProposal(id<LocomotionInputTick>(5), id<LocomotionInputSequence>(1),
                            LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0), {}, {},
                                PlayerMovementControls{int16_t(right), 0, 0})));
                };
                const std::array controls{input(0, 1024), input(1, -1024)};
                NullMetricSink metrics; NullStructuredEventSink events; Observability observability(metrics, events);
                struct RejectPort final : CanonicalDurabilityPort
                {
                    CanonicalDurabilityResult commit(const std::shared_ptr<const CanonicalStatePublication>&,
                        CanonicalRevision, std::span<const DurableCommandOrder>, const CanonicalInventoryWorld*,
                        const CanonicalCombatWorld*, const CanonicalInteractiveObjectWorld*, const CanonicalActorWorld*,
                        const CanonicalWorldState*, const CanonicalScriptState*, std::span<const std::byte>) noexcept override
                    { return CanonicalDurabilityResult::Rejected; }
                } port;
                const auto admitted = [&](const ServerCommandProposal& proposal) {
                    CanonicalCommandReducer reducer(movingPlayers, observability, manifest);
                    auto stagedWorld = world;
                    require(reducer.configureDurability(port, nullptr, nullptr, nullptr, nullptr, &stagedWorld, nullptr, &native),
                        "Physics reducer authority configuration failed");
                    Clock clock;
                    ServerCommandIntakeCoordinator intake(clock, observability, clock.now(), id<ServerTick>(5), IngressOrdinal::initial());
                    require(intake.submit(proposal) == CommandSubmissionResult::Accepted, "Physics command intake failed");
                    clock.value += 5 * 33'333'334;
                    const auto batches = intake.pump();
                    require(batches && batches.batches().size() == 1, "Physics command batch failed");
                    auto pending = reducer.prepareTick(batches.batches().front());
                    require(pending.result() && pending.result().dispositions().size() == 1, "Physics command reduction failed");
                    const auto disposition = pending.result().dispositions().front().disposition();
                    require(pending.candidateState().findPlayer(id<PlayerId>(1))->transform() == movingPlayers.players()[0].transform(),
                        "Movement command wrote a pose before native physics");
                    if (disposition == CommandDisposition::Applied)
                    {
                        require(reducer.stageNativeDoorStep(pending, id<ServerTick>(5), 1.f/30), "Physics reducer composition failed");
                        require(pending.candidateState().findPlayer(id<PlayerId>(1))->transform().position().x()
                            > movingPlayers.players()[0].transform().position().x(), "Physics reducer did not publish its solved root");
                    }
                    return disposition;
                };
                require(admitted(controls[0]) == CommandDisposition::Applied, "Valid controls rejected by reducer");
                const auto& player = movingPlayers.players()[0];
                const auto proposal = [&](ServerCommandPayload payload) {
                    return std::visit([&](auto value) {
                        return ServerCommandProposal(id<SessionId>(1), SessionGeneration::initial(), CommandSequence::initial(),
                            id<CommandId>(1), CanonicalRevision::initial(),
                            EntityPrecondition(player.entityId(), player.entityRevision(), player.authorityEpoch()), std::move(value));
                    }, std::move(payload));
                };
                require(admitted(proposal(PlayerMotionCommandProposal(LinearVelocity3(4096, 0, 0)))) == CommandDisposition::MotionOutOfRange,
                    "V79 accepted legacy velocity authority");
                require(admitted(proposal(CellTransitionCommandProposal(CellId::interior(id<CellSpaceId>(2)))))
                    == CommandDisposition::ObjectInteractionRejected, "V79 accepted a client-authored cell change");
                require(admitted(proposal(PlayerLocomotionCommandProposal(id<LocomotionInputTick>(5), id<LocomotionInputSequence>(1),
                    LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0),
                        Position3(100000, 100000, 100000), player.transform().orientation())))) == CommandDisposition::MotionOutOfRange,
                    "V79 accepted a client-authored pose");
                const auto beforeMovement = image(service);
                auto pendingMovement = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(5), 1.f/30, {}, &world, {}, controls);
                require(pendingMovement && pendingMovement->playerMotions().size() == 2 && image(service) == beforeMovement,
                    "Player controls failed to stage isolated motion");
                auto retryMovement = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(5), 1.f/30, {}, &world, {}, controls);
                require(retryMovement && pendingMovement->playerMotions()[0].root == retryMovement->playerMotions()[0].root,
                    "Player physics retry diverged");
                std::vector<ServerCommandProposal> burst(32, controls[0]);
                burst.push_back(controls[1]);
                auto burstMovement = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(5), 1.f/30, {}, &world, {}, burst);
                require(burstMovement && burstMovement->playerMotions()[0].root == pendingMovement->playerMotions()[0].root
                    && burstMovement->playerMotions()[1].root == pendingMovement->playerMotions()[1].root,
                    "Control burst bought extra simulation time");
                const auto physicsBaseline = native.projectPlayerPhysics(movingPlayers, id<PlayerId>(1), pendingMovement.get());
                require(physicsBaseline && physicsBaseline->valid() && physicsBaseline->consumedCommand == 1,
                    "Candidate lost its acknowledged solver frame");
                require(pendingMovement->commit([](auto) { return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                    && image(service) == beforeMovement, "Rejected player physics leaked a frame");
                require(bool(native.projectInventory(movingPlayers, id<SessionId>(1), id<ServerTick>(5), id<CanonicalRevision>(5), pendingMovement.get())),
                    "Player physics wrapper lost staged inventory projection");
                std::vector<std::byte> durableMovement;
                require(pendingMovement->commit([&](auto bytes) { durableMovement.assign(bytes.begin(), bytes.end());
                        return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed
                    && durableMovement == image(service), "Player physics durability did not install the exact image");
                for (const auto& motion : pendingMovement->playerMotions())
                {
                    auto found = std::ranges::find(placed, motion.player, &CanonicalPlayerEntityState::playerId);
                    *found = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(*found, id<ServerTick>(5),
                        motion.root, motion.velocity, motion.mode));
                }
                movingPlayers = std::get<CanonicalServerState>(createCanonicalServerState(placed, authority.activeSessions()));
                const auto& jumper = movingPlayers.players()[0];
                const std::array turnedControls{ServerCommandProposal(id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(2), id<CommandId>(3), CanonicalRevision::initial(),
                    EntityPrecondition(jumper.entityId(), jumper.entityRevision(), jumper.authorityEpoch()),
                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(6), id<LocomotionInputSequence>(2),
                        LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0x40000000), LinearVelocity3(0, 0, 0), {}, {},
                            PlayerMovementControls{0, 1024, 0})))};
                auto turned = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, turnedControls);
                require(turned && turned->playerMotions()[0].root.position().x() < jumper.transform().position().x()
                    && turned->playerMotions()[0].root.position().y() == jumper.transform().position().y(),
                    "Player controls mirrored OpenMW's clockwise facing");
                const std::array jumpControls{ServerCommandProposal(id<SessionId>(1), SessionGeneration::initial(),
                    id<CommandSequence>(2), id<CommandId>(3), CanonicalRevision::initial(),
                    EntityPrecondition(jumper.entityId(), jumper.entityRevision(), jumper.authorityEpoch()),
                    PlayerLocomotionCommandProposal(id<LocomotionInputTick>(6), id<LocomotionInputSequence>(2),
                        LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0, 0, 0), {}, {},
                            PlayerMovementControls{0, 0, 1024, Turn32::fromValue(0), true})))};
                auto jumping = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, jumpControls);
                require(jumping && jumping->playerMotions()[0].mode == LocomotionMode::Jump
                    && jumping->playerMotions()[0].root.position().z() > jumper.transform().position().z(),
                    "Solved player jump lost remote locomotion presentation");
                auto expired = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(17), 1.f/30, {}, &world, {}, {});
                require(expired && expired->playerMotions().size() == 2
                    && expired->playerMotions()[0].root.position().x() == placed[0].transform().position().x(),
                    "Expired controls continued horizontal movement");
                const auto absent = std::get<CanonicalServerState>(createCanonicalServerState(placed, {}));
                auto resetPlayers = placed;
                const auto& reset = resetPlayers[0];
                resetPlayers[0] = CanonicalPlayerEntityState(reset.playerId(), reset.entityId(), reset.appearanceId(),
                    reset.transform(), LinearVelocity3(0, 0, 0), reset.entityRevision(), reset.authorityEpoch().next().value(),
                    reset.lastSpatialChangeTick(), reset.locomotionMode());
                const auto newEpoch = std::get<CanonicalServerState>(createCanonicalServerState(resetPlayers, movingPlayers.activeSessions()));
                auto stale = native.prepareNativePlayerTick(newEpoch, id<ServerTick>(6), 1.f/30, {}, &world, {}, controls);
                require(stale && stale->playerMotions()[0].root.position().x() == resetPlayers[0].transform().position().x(),
                    "Pre-discontinuity controls moved a new authority epoch");
                auto disconnected = native.prepareNativePlayerTick(absent, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                require(disconnected && disconnected->playerMotions().empty(), "Disconnected players advanced physics");
                if (!(placed[0].transform().position().x() > -350 * 1024 && placed[1].transform().position().x() < 350 * 1024))
                {
                    const auto campaign = readActorCampaign({reinterpret_cast<const char*>(beforeMovement.data()), beforeMovement.size()});
                    throw std::runtime_error("Player controls did not move independently: x="
                        + std::to_string(placed[0].transform().position().x()) + "," + std::to_string(placed[1].transform().position().x())
                        + " knocked=" + std::to_string(campaign.combat->knockedDown[0]) + ","
                        + std::to_string(campaign.combat->knockedDown[1]));
                }
                for (size_t i = 0; i < 2; ++i) { records[i].characterProfile = completed[i]; records[i].savedPlayer = placed[i]; }
                auto establishedPhysics = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
                InventoryHost restoredPhysics(descriptor, manifest, *establishedPhysics, *crypto, durableMovement);
                require(image(restoredPhysics.service()) == durableMovement, "Player physics recovery changed durable frames");
                auto frozen = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                require(frozen && frozen->playerMotions().empty(), "Recovered controls moved before new authenticated input");
                auto continuation = native.prepareNativePlayerTick(movingPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, controls);
                auto recovered = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, controls);
                std::vector<std::byte> continued, resumed;
                require(continuation && recovered
                    && continuation->commit([&](auto bytes) { continued.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                    && recovered->commit([&](auto bytes) { resumed.assign(bytes.begin(), bytes.end()); return CanonicalDurabilityResult::Rejected; }) == CanonicalDurabilityResult::Rejected
                    && continued == resumed, "Player physics recovery replay diverged");
                const auto noPlayers = std::get<CanonicalServerState>(createCanonicalServerState({}, {}));
                auto vanished = restoredPhysics.service().prepareNativePlayerTick(noPlayers, id<ServerTick>(6), 1.f/30, {}, &world, {}, {});
                require(vanished && vanished->commit([](auto) { return CanonicalDurabilityResult::Rejected; })
                    == CanonicalDurabilityResult::Rejected && image(restoredPhysics.service()) == durableMovement,
                    "Rejected player expiration removed live collision frames");
                require(vanished->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed, "Player expiration did not retire physical hulls");
                const auto retiredImage = image(restoredPhysics.service());
                const auto retired = readActorCampaign({reinterpret_cast<const char*>(retiredImage.data()), retiredImage.size()});
                require(!retired.playerFrames[0].root && !retired.playerFrames[1].root,
                    "Expired canonical players retained invisible collision hulls");
                auto rejoined = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(7), 1.f/30, {}, &world, {}, controls);
                require(rejoined && rejoined->playerMotions().size() == 2,
                    "Rejoined players could not rebuild retired collision hulls");
                require(rejoined->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                    == CanonicalDurabilityResult::Committed, "Rejoined player frame installation failed");
                const auto installMotions = [&](const PreparedNativeInventory& frame, uint64_t time) {
                    for (const auto& motion : frame.playerMotions())
                    {
                        const auto found = std::ranges::find(placed, motion.player, &CanonicalPlayerEntityState::playerId);
                        require(found != placed.end(), "Jump frame named an unknown player");
                        auto& current = *found;
                        current = std::get<CanonicalPlayerEntityState>(advanceCanonicalSpatialState(current,
                            id<ServerTick>(time), motion.root, motion.velocity, motion.mode));
                    }
                    movingPlayers = std::get<CanonicalServerState>(createCanonicalServerState(placed, authority.activeSessions()));
                };
                installMotions(*rejoined, 7);
                const auto pulse = [&](uint64_t time, bool held) {
                    const auto& current = movingPlayers.players()[0];
                    return ServerCommandProposal(id<SessionId>(1), SessionGeneration::initial(),
                        id<CommandSequence>(time - 6), id<CommandId>(time - 6), CanonicalRevision::initial(),
                        EntityPrecondition(current.entityId(), current.entityRevision(), current.authorityEpoch()),
                        PlayerLocomotionCommandProposal(id<LocomotionInputTick>(time), id<LocomotionInputSequence>(time - 6),
                            LocomotionIntent(LocomotionMode::Walk, Turn32::fromValue(0), LinearVelocity3(0,0,0), {}, {},
                                PlayerMovementControls{0,0,int16_t(held ? 1024 : 0),Turn32::fromValue(0),true})));
                };
                bool landed = false;
                uint64_t time = 8;
                const auto groundHeight = placed[0].transform().position().z();
                for (; time < 68; ++time)
                {
                    const std::array repeated{pulse(time, false)};
                    auto frame = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(time),
                        1.f/30, {}, &world, {}, repeated);
                    require(frame && frame->commit([](auto) { return CanonicalDurabilityResult::Committed; })
                        == CanonicalDurabilityResult::Committed, "Repeated jump pulse preparation failed");
                    if (time == 8) require(frame->playerMotions()[0].root.position().z() > groundHeight,
                        "First latched jump pulse was lost");
                    installMotions(*frame, time);
                    if (time > 8 && frame->playerMotions()[0].physics.grounded) { landed = true; ++time; break; }
                }
                require(landed, "Latched jump did not land within the bounded fixture");
                const std::array repeated{pulse(time, false)};
                auto repeat = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(time),
                    1.f/30, {}, &world, {}, repeated);
                require(repeat && repeat->playerMotions()[0].root.position().z() == groundHeight
                    && repeat->commit([](auto) { return CanonicalDurabilityResult::Committed; }) == CanonicalDurabilityResult::Committed,
                    "Unacknowledged jump pulse jumped again after landing");
                installMotions(*repeat, time++);
                const std::array held{pulse(time, true)};
                auto heldJump = restoredPhysics.service().prepareNativePlayerTick(movingPlayers, id<ServerTick>(time),
                    1.f/30, {}, &world, {}, held);
                require(heldJump && heldJump->playerMotions()[0].root.position().z() > groundHeight,
                    "Held jump axis lost stock repeat behavior");
                std::cout << "player physics: controls/hulls, two players, rejected durability/retry, coherent image/restart (synthetic)\n";
                return;
            }
            service.synchronizeCells(offline);
            require(native.activeActorCollisionBodies() == 0, "Completed characters kept offline simulation loaded");
            const auto& weapon = *source.store().get<ESM::Weapon>().find(ESM::RefId::stringRefId("iron shortsword"));
            require(!native.characterBinding().mPlayerMelee[0](&weapon, "thrust").identity().empty(),
                "Selected character weapon resources failed while unloaded");
            service.synchronizeCells(authority);
            saved = image(service);
            for (size_t index = 0; index < 2; ++index)
            {
                const auto& body = *native.characterBinding().mActors[index].mCharacterBody;
                require(body.mName == completed[index].name() && body.mSpells.mList.size() == completed[index].derived().startingSpells.size(),
                    "Completed body/name/known spells differ from profile");
                require(index ? body.mClass.empty() : characterRecordId(body.mClass.getRefIdString()) == cls->id.value(),
                    "Completed body inherited the template class");
                records[index].characterProfile = completed[index]; records[index].savedPlayer = authority.players()[index];
            }
            auto established = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, records));
            InventoryHost restarted(descriptor, manifest, *established, *crypto, saved);
            require(image(restarted.service()) == saved, "Concrete character restart changed durable inventory/body/resources");
            auto originalView = service.projectInventory(authority, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4));
            auto restartedView = restarted.service().projectInventory(authority, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4));
            require(originalView && restartedView && originalView->playerInventory == restartedView->playerInventory,
                "Character restart regenerated starting item identities");
            const std::vector expectedAppearances{PublicPlayerAppearance{id<PlayerId>(1), *completed[0].appearance()},
                PublicPlayerAppearance{id<PlayerId>(2), *completed[1].appearance()}};
            require(originalView->equipment->appearances == expectedAppearances
                && restartedView->equipment->appearances == expectedAppearances && restartedView->equipment->characterBodies,
                "Restart lost established public body selections");
            auto separatedPlayers = std::vector(authority.players().begin(), authority.players().end());
            const auto& other = separatedPlayers[1];
            separatedPlayers[1] = CanonicalPlayerEntityState(other.playerId(), other.entityId(), other.appearanceId(),
                Transform(CellId::interior(id<CellSpaceId>(8)), other.transform().position(), other.transform().orientation()), other.linearVelocity(),
                other.entityRevision(), other.authorityEpoch(), other.lastSpatialChangeTick(), other.locomotionMode());
            const auto separated = std::get<CanonicalServerState>(createCanonicalServerState(separatedPlayers, authority.activeSessions()));
            const auto separatedView = service.projectInventory(separated, id<SessionId>(1), id<ServerTick>(4), id<CanonicalRevision>(4));
            require(separatedView && separatedView->equipment->appearances == std::vector<PublicPlayerAppearance>{expectedAppearances[0]},
                "Public body escaped cell interest filtering");
            const auto decoded = readActorCampaign({reinterpret_cast<const char*>(saved.data()), saved.size()});
            require(!decoded.characterProfiles[0].empty() && !decoded.characterProfiles[1].empty(),
                "Native completion did not persist both profiles");
            for (size_t index = 0; index < 2; ++index)
            {
                float bonus = 0;
                for (const auto& effect : decoded.timedEffects)
                    if (effect.actor == index && effect.effectIndex == uint64_t(ESM::MagicEffect::refIdToIndex(ESM::MagicEffect::FortifyMaximumMagicka)))
                        bonus += effect.magnitude;
                const auto& stats = decoded.combat->actors[index];
                const auto multiplier = source.store().get<ESM::GameSetting>().find("fPCbaseMagickaMult")->mValue.getFloat();
                require(bonus > 0 && stats[9][0] == (stats[1][0] + stats[1][1]) * (multiplier + .1f * bonus)
                    && stats[9][2] == stats[9][0] + stats[9][1], "Character sources used NPC magicka context or unfilled resources");
            }
            auto badMagic = saved; badMagic[0] ^= std::byte{1};
            bool badMagicRejected = false;
            try { readActorCampaign({reinterpret_cast<const char*>(badMagic.data()), badMagic.size()}); }
            catch (const std::exception&) { badMagicRejected = true; }
            require(badMagicRejected, "Corrupted actor campaign magic accepted");
            auto corrupt = saved;
            corrupt[CanonicalActorCampaignHeaderBytes + 16] ^= std::byte{1};
            bool invalid = false;
            try { InventoryHost bad(descriptor, manifest, *established, *crypto, corrupt); }
            catch (const std::exception&) { invalid = true; }
            require(invalid, "Malformed native character metadata accepted");
            auto partialRecords = records; partialRecords[1].characterProfile = CharacterProfile::fresh(); partialRecords[1].savedPlayer.reset();
            auto partialRegistry = std::get<std::unique_ptr<PlayerIdentityRegistry>>(PlayerIdentityRegistry::create(*crypto, storage, partialRecords));
            InventoryHost partial(descriptor, manifest, *partialRegistry, *crypto, first);
            auto uncertain = partial.service().prepareCharacterCompletion(authority, id<PlayerId>(2), completed[1], id<ServerTick>(3));
            require(uncertain && uncertain->commit([](auto) { return CanonicalDurabilityResult::Failed; }) == CanonicalDurabilityResult::Failed
                && partial.service().inventoryImage().empty(), "Uncertain completion did not close native gameplay");
            std::cout << "chargen native installer: two bodies isolated; inventory/stats/spells/resources staged; cancel/reject/retry/stale atomic; restart exact; uncertain closed (synthetic)\n";
            return;
        }
    }
}
