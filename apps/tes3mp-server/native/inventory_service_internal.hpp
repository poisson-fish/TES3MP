#ifndef TES3MP_NATIVE_INVENTORY_SERVICE_INTERNAL_HPP
#define TES3MP_NATIVE_INVENTORY_SERVICE_INTERNAL_HPP

#include <apps/openmw/mwmechanics/jump.hpp>
#include <apps/openmw/mwmechanics/deathanimation.hpp>
#include "stock_actor_script.hpp"
#include <apps/openmw/mwmechanics/aifollow.hpp>
#include <apps/openmw/mwmechanics/aitravel.hpp>
#include <apps/openmw/mwmechanics/aiescort.hpp>
#include <apps/openmw/mwmechanics/objectmagic.hpp>
#include <numbers>
#include "inventory_service.hpp"
#include <apps/openmw/mwdialogue/filter.hpp>
#include "character_construction.hpp"
#include "actor_inventory.hpp"
#include "actor_campaign.hpp"
#include "magic_runtime.hpp"
#include "ai_magic.hpp"
#include <apps/openmw/mwmechanics/combat.hpp>
#include <apps/openmw/mwmechanics/crimeresult.hpp>
#include <apps/openmw/mwmechanics/disposition.hpp>
#include <apps/openmw/mwmechanics/werewolfstats.hpp>
#include "faction_scripts.hpp"
#include <apps/openmw/mwmechanics/airating.hpp>
#include <apps/openmw/mwmechanics/aitimer.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwworld/cell.hpp>
#include <apps/openmw/mwworld/inventoryrecordid.hpp>
#include <apps/openmw/mwworld/manualref.hpp>
#include <apps/openmw/mwworld/inventoryitem.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/containeradd.hpp>
#include <apps/openmw/mwclass/armor.hpp>
#include <apps/openmw/mwclass/clothing.hpp>
#include <apps/openmw/mwclass/creature.hpp>
#include <apps/openmw/mwclass/npcmovement.hpp>
#include <apps/openmw/mwmechanics/meleestate.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwmechanics/drawstate.hpp>
#include <apps/openmw/mwmechanics/weapontype.hpp>
#include <apps/openmw/mwmechanics/spellutil.hpp>
#include <apps/openmw/mwmechanics/autocalcspell.hpp>
#include <apps/openmw/mwmechanics/spellresistance.hpp>
#include <apps/openmw/mwmechanics/spelleffects.hpp>
#include <apps/openmw/mwmechanics/spells.hpp>
#include <apps/openmw/mwmechanics/activespells.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/esm3/loadalch.hpp>
#include <components/esm3/loadarmo.hpp>
#include <components/esm3/loadligh.hpp>
#include <components/esm3/loadlock.hpp>
#include <components/esm3/loadprob.hpp>
#include <components/esm3/loadspel.hpp>
#include <components/esm3/loadench.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadfact.hpp>
#include <components/esm3/statstate.hpp>
#include <components/misc/rng.hpp>
#include <components/misc/constants.hpp>
#include <tes3mp/melee_combat.hpp>
#include <algorithm>
#include <bit>
#include <climits>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <set>
#include <cstdio>
#include <stdexcept>


namespace TES3MP::Native
{
    void bindCharacterResources(InventoryServiceBinding& binding, size_t index,
        std::shared_ptr<const ESM::NPC> body);

    namespace InventoryDetail
    {
        // Core personal scripts never borrow a live NPC/player writer.
        struct PersonalReferenceResolver final : MWScript::ReferenceResolver
        {
            MWWorld::Ptr resolve(const MWScript::ExecutionContext&, const ESM::RefId&, bool) const override
            { throw std::invalid_argument("Personal physical reference services not admitted"); }
        };

        constexpr uint64_t PhysicalAttackRetryTicks = 64;

        class SealedCommitter final : public EquipmentSessionCommitter
        {
            EquipmentSessionCommitter& mSink;
            const EquipmentBytes& mImage;
        public:
            SealedCommitter(EquipmentSessionCommitter& sink, const EquipmentBytes& image) : mSink(sink), mImage(image) {}
            PersistenceResult commit(std::span<const char>) noexcept override { return mSink.commit(mImage); }
        };

        struct ActorDisposition
        {
            int fight = 0;
            int flee = 0;
            float charm = 0;
            bool calm = false;
            bool commanded = false;
            bool fightModified = false;
        };

        struct CombatPlayerCount { size_t count = 0; };

        struct CandidateCondition
        {
            EquipmentRuntime::EquippedWeaponCondition item;
            float remainder;
        };

        struct ExpandedEffectResult
        {
            InstantSpellResult target;
            std::vector<std::optional<ActorCasterIdentity>> deaths;
        };

        ESM::SpellList actorSpells(const MWWorld::Ptr& actor, const MWWorld::ESMStore* content = nullptr);
        bool rangedWeapon(const ESM::Weapon* weapon, bool extended);
        bool rangedSources(const ESM::Weapon& weapon, const ESM::Weapon& ammunition,
            const MWWorld::ESMStore& store, const InventoryServiceBinding& binding);
        const ESM::ObjectState* equippedAmmunition(const PlainEquipmentValues& values,
            const MWWorld::ESMStore& store, const ESM::Weapon& weapon, const InventoryServiceBinding& binding);
        uint64_t spellRecordId(ESM::RefId id);
        const ESM::Enchantment* enchantmentBySource(const MWWorld::ESMStore& content, uint64_t source);
        const ESM::Spell* spellBySource(const MWWorld::ESMStore& content, uint64_t source);
        bool fatigueKnockout(const MWMechanics::CreatureStats& stats, bool stockBase);
        ActorCampaignCombat initialCombat(std::span<const ESM::RefId> actors, size_t playerCount,
            const MWWorld::ESMStore& content, uint32_t seed, bool stockBase,
            std::span<const uint64_t> placements = {});
        std::pair<bool, bool> aiActorKind(const MWWorld::Ptr& actor);
        ActorDisposition committedDisposition(const MWWorld::ESMStore& content, ESM::RefId base,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor, const ActorAiState* ai = nullptr);
        ESM::StatState<float> combatStat(const std::array<float, 5>& fields);
        bool absorbStat(ESM::RefId id);
        int drainDynamic(ESM::RefId id);
        int absorbDynamic(ESM::RefId id);
        bool hasParalysis(std::span<const ActorCampaignTimedEffect> effects, size_t actor);
        void applyEffectStats(MWMechanics::NpcStats& stats, const MWWorld::ESMStore& content,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor, float direction,
            CombatPlayerCount players = {});
        MWMechanics::NpcStats loadCombatStats(const MWWorld::ESMStore& content,
            const std::array<std::array<float, 5>, ActorCampaignCombat::StatCount>& fields,
            std::span<const ActorCampaignTimedEffect> effects = {}, size_t actor = 0,
            CombatPlayerCount players = {}, bool werewolf = false);
        bool timedDamage(ESM::RefId id);
        bool timedRestore(ESM::RefId id);
        std::optional<CandidateCondition> equippedCandidateCondition(const PlainEquipmentValues& values,
            int slot, const MWWorld::ESMStore& store);
        uint64_t gameTimeMilliseconds(const CanonicalWorldState* world);
        bool sameCondition(const ActorCampaignCombat::ConditionSource& condition,
            size_t actor, uint64_t source);
        bool corprusStatOverlay(ESM::RefId id);
        void applySafePermanentStatEffect(MWMechanics::NpcStats& target, const ESM::ENAMstruct& effect,
            float magnitude, const MWWorld::ESMStore& content, std::span<const ActorCampaignTimedEffect> effects,
            size_t actor, bool affectsBase = false, bool isPlayer = false);
        void applyCorprusOnce(MWMechanics::NpcStats& target, const ActorCampaignTimedEffect& effect,
            const MWWorld::ESMStore& content, bool uncappedFatigue,
            std::span<const ActorCampaignTimedEffect> effects = {}, size_t actor = 0, bool isPlayer = false);
        bool supportedTimedStatus(ESM::RefId id);
        void addTimedResistance(MWMechanics::NpcStats& stats,
            std::span<const ActorCampaignTimedEffect> effects, size_t actor);
        void stageTimedResistance(const PreparedInstantEffects& plan, int range, size_t actor,
            uint64_t tick, std::vector<ActorCampaignTimedEffect>& effects);
        void stageActorEffects(const PreparedInstantEffects& plan, int range, size_t actor,
            MWMechanics::NpcStats& target, uint64_t tick, ActorCasterIdentity caster, uint64_t source,
            uint64_t sourceKind, Misc::Rng::Generator& rng, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, bool lifecycle, uint64_t ordinal = 0,
            CombatPlayerCount players = {});
        InstantSpellResult resolveActorEffects(const PreparedInstantEffects& plan, int range, size_t actor,
            MWMechanics::NpcStats& target, uint64_t tick, ActorCasterIdentity caster, uint64_t source,
            uint64_t sourceKind, Misc::Rng::Generator& rng, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, bool lifecycle, bool uncappedDamageFatigue,
            std::span<const uint64_t> ordinals = {}, CombatPlayerCount players = {});
        void saveCombatStats(std::array<std::array<float, 5>, ActorCampaignCombat::StatCount>& fields,
            const MWMechanics::NpcStats& stats,
            std::span<const ActorCampaignTimedEffect> effects = {}, size_t actor = 0);
        bool reconcileConstants(const MWWorld::PlainEquipmentValues& values, size_t actor, ActorCasterIdentity caster,
            uint64_t tick, const MWWorld::ESMStore& content, bool general,
            std::vector<ActorCampaignTimedEffect>& effects, Misc::Rng::Generator* rng,
            bool expanded, bool specialConditions, bool movementEffects, bool aiDecisions,
            bool npcActor, bool undeadActor, bool levitationEnabled = true, bool objectEffects = false,
            bool equipmentEffects = false, bool summonEffects = false, bool passiveSelf = false,
            const std::function<float(size_t, ESM::RefId, bool, Misc::Rng::Generator&)>& resistance = {});
        bool reconcilePassiveActorEffects(const MWWorld::Ptr& ptr, size_t actor, ActorCasterIdentity caster,
            uint64_t tick, const MWWorld::ESMStore& content,
            std::vector<ActorCampaignTimedEffect>& effects, Misc::Rng::Generator* rng,
            bool movementEffects, bool aiEffects, bool npcActor, bool undeadActor,
            bool levitationEnabled = true, bool objectEffects = false, bool equipmentEffects = false,
            bool summonEffects = false, bool nativeSources = false, bool passiveSelf = false);
        std::optional<ActorCasterIdentity> updateEffectResources(ActorCampaignCombat& combat, size_t actor,
            const MWWorld::ESMStore& content, std::span<const ActorCampaignTimedEffect> previous,
            std::span<const ActorCampaignTimedEffect> current, bool retainKnockout);
        ExpandedEffectResult resolveExpandedEffects(const PreparedInstantEffects& plan, int range, size_t targetIndex,
            MWMechanics::NpcStats& target, ActorCasterIdentity caster, uint64_t source, uint64_t sourceKind,
            uint64_t tick, ActorCampaignCombat& combat, std::vector<ActorCampaignTimedEffect>& effects,
            std::span<const ActorCasterIdentity> identities, const MWWorld::ESMStore& content,
            Misc::Rng::Generator& rng, bool uncappedFatigue, bool classicReflect,
            std::span<const std::pair<bool, bool>> actorKinds,
            std::span<const uint64_t> ordinals, MWMechanics::NpcStats* externalCaster = nullptr,
            bool ignoreResistance = false, const std::function<float(size_t)>& sunExposure = {},
            const std::function<void(size_t, ESM::RefId, float)>& disintegrate = {},
            const std::function<bool(size_t, ESM::RefId)>& castable = {},
            const std::function<bool(ActorCampaignTimedEffect&, bool)>& equipmentMagic = {},
            const std::function<void(size_t, ESM::RefId)>& travelMagic = {},
            const std::function<void(size_t, uint64_t, uint8_t)>& presentation = {});
        std::string identity(const InventoryServiceBinding& binding, const MWWorld::ESMStore& content);
        std::vector<EquipmentContainerBinding> containers(const InventoryServiceBinding& binding);
        std::optional<std::vector<ESM::CellRef>> worldItems(const InventoryServiceBinding& binding);
        std::optional<EquipmentSessionValues::WorldCells> worldCells(const InventoryServiceBinding& binding);
        Position3 worldPosition(const ESM::CellRef& ref);
        ItemStackId wireId(ESM::RefNum id);
        ItemStackId worldId(ESM::RefNum ref, const InventoryServiceBinding::WorldItems& domain);
        InventoryInstanceId nativeId(ItemStackId id);
        inline constexpr uint64_t ForeignStackPrefix = 0x7e53000000000000ULL;
        inline constexpr uint64_t ForeignStackMask = 0xffff000000000000ULL;
        inline bool isForeignStackId(ItemStackId id) noexcept
        { return (id.value() & ForeignStackMask) == ForeignStackPrefix; }
        inline ItemStackId makeForeignStackId(uint32_t storyIndex, uint32_t itemIndex)
        {
            return ItemStackId::fromValue(
                ForeignStackPrefix | (uint64_t(storyIndex & 0xffffu) << 32) | uint64_t(itemIndex + 1)).value();
        }
        inline std::pair<uint32_t, uint32_t> decodeForeignStackId(ItemStackId id) noexcept
        {
            return { uint32_t((id.value() >> 32) & 0xffffu), uint32_t((id.value() & 0xffffffffu) - 1u) };
        }
        std::vector<CanonicalItemStack> stacks(const MWWorld::PlainEquipmentValues& values,
            const std::map<ESM::RefId, ItemPrototypeId>& items, const MWWorld::ESMStore& content,
            const InventoryServiceBinding::WorldItems* world = nullptr);
        std::variant<PlayerId, ActorId> wireCaster(ActorCasterIdentity caster);
        bool playerTravelEffects(const PreparedInstantEffects& effects);
        std::vector<PersonalScripts::ItemBalance> extractPersonalPlayerItems(const PlainEquipmentValues& values,
            const MWWorld::ESMStore& store,
            std::span<const PersonalScripts::Prepared::StagedItemTransfer> pending = {}, uint64_t character = 0);
        std::vector<size_t> stagePersonalItemTransfers(EquipmentSessionValues& values, const MWWorld::ESMStore& store,
            std::span<const PlayerId> players,
            std::span<const PersonalScripts::Prepared::StagedItemTransfer> transfers,
            std::shared_ptr<const MWWorld::EquipmentScriptLocals> scriptLocals = nullptr);
        bool commitPersonalPartyChange(const PersonalScripts::Prepared& prepared, InventoryServiceBinding& binding,
            std::optional<PersonalScripts::State>& currentState, EquipmentBytes& currentPersonalImage,
            EquipmentBytes& currentActorImage, bool& failedClosed, const NativeInventoryCommit& persist,
            const std::function<std::vector<SavedPersonalStory>(const PersonalScripts::State&)>& collectSparse = {});
    }

    struct StagedCrimeTrigger
    {
        PlayerId offender;
        MWMechanics::CrimeOffense offense = MWMechanics::CrimeOffense::Theft;
        ESM::RefId ownerId;
        ESM::RefId ownerFaction;
        int ownerFactionRank = 0;
        ESM::RefId itemId;
        int itemValue = 0;
        uint32_t itemCount = 0;
        uint64_t victimPlacement = 0;
        bool isPickpocket = false;
        bool isEvidenceChest = false;
    };

    class InventoryService::Transaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        CanonicalServerState players;
        PreparedCommand prepared;
        std::optional<StagedCrimeTrigger> crimeTrigger;
        Transaction(InventoryService& owner, const CanonicalServerState& state, PreparedCommand command,
            std::optional<StagedCrimeTrigger> crime = std::nullopt)
            : service(owner), players(state), prepared(std::move(command)), crimeTrigger(std::move(crime)) {}
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        try
        {
            struct Sink final : EquipmentSessionCommitter
            {
                const NativeInventoryCommit& persist;
                explicit Sink(const NativeInventoryCommit& value) : persist(value) {}
                PersistenceResult commit(std::span<const char> image) noexcept override
                {
                    const auto result = persist(std::as_bytes(image));
                    return result == CanonicalDurabilityResult::Committed ? PersistenceResult::Accepted
                        : result == CanonicalDurabilityResult::Rejected ? PersistenceResult::Rejected
                        : PersistenceResult::Uncertain;
                }
            } sink(persist);
            std::unique_ptr<const InventoryTransferSuccess> success;
            EquipmentBytes bytes;
            const auto result = service.commit(players, prepared, sink, success, bytes);
            return result == PersistenceResult::Accepted ? CanonicalDurabilityResult::Committed
                : result == PersistenceResult::Rejected ? CanonicalDurabilityResult::Rejected
                : CanonicalDurabilityResult::Failed;
        }
        catch (...) { return CanonicalDurabilityResult::Rejected; }
    };

    class InventoryService::EquipmentTransaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        CanonicalServerState players;
        std::optional<ServerApp::InventoryCommandBinding> binding;
        EquipmentRuntime::PreparedEquipment prepared;
        EquipmentTransaction(InventoryService& owner, const CanonicalServerState& state,
            std::optional<ServerApp::InventoryCommandBinding> bound, EquipmentRuntime::PreparedEquipment candidate)
            : service(owner), players(state), binding(std::move(bound)), prepared(std::move(candidate)) {}
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        try
        {
            if (binding) service.validate(players, *binding);
            auto retained = service.sealInventory(prepared.image());
            EquipmentBytes core(prepared.image().begin(), prepared.image().end());
            struct Sink final : EquipmentSessionCommitter
            {
                const NativeInventoryCommit& persist;
                explicit Sink(const NativeInventoryCommit& value) : persist(value) {}
                PersistenceResult commit(std::span<const char> image) noexcept override
                {
                    const auto result = persist(std::as_bytes(image));
                    return result == CanonicalDurabilityResult::Committed ? PersistenceResult::Accepted
                        : result == CanonicalDurabilityResult::Rejected ? PersistenceResult::Rejected : PersistenceResult::Uncertain;
                }
            } sink(persist);
            std::unique_ptr<const EquipmentSuccess> success;
            EquipmentBytes bytes;
            InventoryDetail::SealedCommitter sealed(sink, retained);
            const auto result = service.mRuntime.commit(prepared, sealed, success, bytes);
            if (result == PersistenceResult::Accepted)
            {
                service.mImage.swap(retained);
                service.mCoreImage.swap(core);
                service.retireCommittedEffects();
            }
            return result == PersistenceResult::Accepted ? CanonicalDurabilityResult::Committed
                : result == PersistenceResult::Rejected ? CanonicalDurabilityResult::Rejected : CanonicalDurabilityResult::Failed;
        }
        catch (...) { return CanonicalDurabilityResult::Rejected; }
    };

    class InventoryService::WorldTransaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        CanonicalServerState players;
        ServerApp::InventoryCommandBinding binding;
        EquipmentRuntime::PreparedWorldTransfer prepared;
        std::optional<StagedCrimeTrigger> crimeTrigger;
        WorldTransaction(InventoryService& owner, const CanonicalServerState& state,
            ServerApp::InventoryCommandBinding bound, EquipmentRuntime::PreparedWorldTransfer candidate,
            std::optional<StagedCrimeTrigger> crime = std::nullopt)
            : service(owner), players(state), binding(std::move(bound)), prepared(std::move(candidate)),
              crimeTrigger(std::move(crime)) {}
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        try
        {
            service.validate(players, binding);
            auto retained = service.sealInventory(prepared.image());
            EquipmentBytes core(prepared.image().begin(), prepared.image().end());
            struct Sink final : EquipmentSessionCommitter
            {
                const NativeInventoryCommit& persist;
                explicit Sink(const NativeInventoryCommit& value) : persist(value) {}
                PersistenceResult commit(std::span<const char> image) noexcept override
                {
                    const auto result = persist(std::as_bytes(image));
                    return result == CanonicalDurabilityResult::Committed ? PersistenceResult::Accepted
                        : result == CanonicalDurabilityResult::Rejected ? PersistenceResult::Rejected : PersistenceResult::Uncertain;
                }
            } sink(persist);
            EquipmentBytes bytes;
            InventoryDetail::SealedCommitter sealed(sink, retained);
            const auto result = service.mRuntime.commit(prepared, sealed, bytes);
            if (result == PersistenceResult::Accepted)
            {
                service.mImage.swap(retained);
                service.mCoreImage.swap(core);
                service.retireCommittedEffects();
            }
            return result == PersistenceResult::Accepted ? CanonicalDurabilityResult::Committed
                : result == PersistenceResult::Rejected ? CanonicalDurabilityResult::Rejected : CanonicalDurabilityResult::Failed;
        }
        catch (...) { return CanonicalDurabilityResult::Rejected; }
    };

    class InventoryService::TeleportTransaction final : public PreparedNativeInventory
    {
        Transform mDestination;
        EquipmentBytes mBefore;
        bool mConsumed = false;
    public:
        InventoryService& service;
        TeleportTransaction(InventoryService& owner, Transform destination)
            : mDestination(destination), mBefore(owner.mImage), service(owner) {}
        std::optional<Transform> playerDestination() const override { return mDestination; }
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        {
            if (mConsumed || service.inventoryImage().empty() || service.mImage != mBefore)
                return CanonicalDurabilityResult::Rejected;
            try
            {
                // ActorTransaction composes this inventory image with the staged
                // simulation image. Passing inventoryImage() would nest an actor
                // campaign inside another actor campaign in navigation runtimes.
                const auto result = persist(std::as_bytes(std::span(service.mImage)));
                if (result != CanonicalDurabilityResult::Rejected) mConsumed = true;
                if (result == CanonicalDurabilityResult::Failed) service.mRuntime.mFailedClosed = true;
                return result;
            }
            catch (...) { service.mRuntime.mFailedClosed = true; return CanonicalDurabilityResult::Failed; }
        }
    };

    class InventoryService::AttackTransaction final : public PreparedNativeInventory
    {
    public:
        ClientMeleeAttackCommand attack;
        PlayerId attacker;
        uint64_t life;
        std::unique_ptr<AttackTransaction> concurrent;
        std::unique_ptr<SpellTransaction> concurrentSpells;
        AttackTransaction(ClientMeleeAttackCommand input, PlayerId player, uint64_t generation)
            : attack(std::move(input)), attacker(player), life(generation) {}
        ~AttackTransaction() override;
        bool changesInventory() const noexcept override { return false; }
        // The actor tick owns persistence. A bare attack is never a durability candidate.
        CanonicalDurabilityResult commit(const NativeInventoryCommit&) noexcept override
        { return CanonicalDurabilityResult::Rejected; }
    };

    class InventoryService::SpellTransaction final : public PreparedNativeInventory
    {
    public:
        ClientMagicUseCommand use;
        PlayerId caster;
        PreparedInstantSpell spell;
        std::optional<ItemCharge> charge;
        uint64_t effectSource = 0, life = 1;
        std::unique_ptr<SpellTransaction> concurrent;
        std::unique_ptr<AttackTransaction> concurrentAttacks;
        SpellTransaction(ClientMagicUseCommand input, PlayerId player, PreparedInstantSpell record,
            std::optional<ItemCharge> spent = {}, uint64_t effect = 0, uint64_t generation = 1)
            : use(std::move(input)), caster(player), spell(std::move(record)),
              charge(std::move(spent)), effectSource(effect), life(generation) {}
        bool changesInventory() const noexcept override { return false; }
        CanonicalDurabilityResult commit(const NativeInventoryCommit&) noexcept override
        { return CanonicalDurabilityResult::Rejected; }
    };

    inline InventoryService::AttackTransaction::~AttackTransaction() = default;

    class InventoryService::DialogueTransaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        uint64_t beforeGeneration = 0;
        PersonalScripts::State state;
        std::vector<ReliablePersonalDialogue> outputs;
        std::vector<PersonalScripts::Prepared::StagedItemTransfer> itemTransfers;
        std::vector<PersonalScripts::WorldAiMutation> worldAiMutations;
        std::vector<bool> containerActivations;
        std::map<uint64_t, ActiveDialogue> activeDialogues;
        std::map<PlayerId, PickpocketSessionCue> pickpocketSessions;
        std::map<PlayerId, std::vector<std::string>> notifications;
        std::vector<std::pair<CellId, ActorVoiceCue>> voiceCues;
        std::vector<std::pair<PlayerId, int32_t>> persuasionUpdates; // {player, speakerIndex} handled via combat state
        struct PersuasionEffect
        {
            PlayerId player;
            uint64_t speakerPlacement = 0;
            uint64_t speakerLife = 0;
            int32_t permDispDelta = 0;
            int32_t tempDispDelta = 0;
            int32_t fightDelta = 0;
            int32_t fleeDelta = 0;
            int32_t goldCost = 0;
            bool speechcraftSuccess = false;
            bool isBribe = false;
        };
        std::vector<PersuasionEffect> persuasionEffects;
        struct PickpocketEvent
        {
            PlayerId player;
            uint64_t targetPlacement = 0;
            uint64_t targetLife = 0;
            bool opening = false;
            bool detected = false;
        };
        std::vector<PickpocketEvent> pickpocketEvents;
        bool stateModified = false;
        size_t invocations = 0;
        size_t partyCommands = 0;
        DialogueTransaction(InventoryService& owner)
            : service(owner)
            , beforeGeneration(owner.mActorImageGeneration)
            , state(*owner.mPersonalScriptState)
            , containerActivations(owner.playerCount())
            , activeDialogues(owner.mActiveDialogues)
        {
        }
        bool changesInventory() const noexcept override { return false; }
        CanonicalDurabilityResult commit(const NativeInventoryCommit&) noexcept override
        {
            return CanonicalDurabilityResult::Rejected;
        }
    };

    class InventoryService::ActorTransaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        std::unique_ptr<PreparedNativeInventory> command;
        std::unique_ptr<PreparedNativeInventory> retryCommand;
        std::unique_ptr<InteriorActorScene::Prepared> actor;
        std::optional<MeleeAnimation> melee;
        std::optional<ActorCampaignCombat> combat;
        std::optional<ActorCampaignLife> life;
        std::vector<ActorCampaignLife> neighborLives;
        std::unique_ptr<InventoryServiceBinding> membership;
        std::shared_ptr<InteriorActorScene> memberScene;
        std::vector<PlainEquipmentValues> memberBaselines;
        std::vector<ActorCampaignProjectile> projectiles;
        std::vector<ActorCampaignTimedEffect> timedEffects;
        std::optional<ActorCampaignCast> casting;
        std::unique_ptr<EquipmentRuntime::PreparedRespawn> respawn;
        std::unique_ptr<EquipmentRuntime::PreparedProjectileLoot> loot;
        std::vector<MeleeCombatEvent> playerHits;
        std::vector<ActorMeleeCombatEvent> actorHits;
        std::vector<PlayerMeleeCombatEvent> playerVsPlayerHits;
        std::vector<MagicUseCombatEvent> spellCasts;
        std::vector<MagicImpactCue> magicImpactCues;
        std::vector<WeaponWear> wear;
        std::vector<ItemCharge> charges;
        std::vector<std::pair<PlayerId, Transform>> relocations;
        EquipmentBytes wornCore, wornInventory, respawnCore;
        std::optional<SharedWorldScript::Prepared> sharedScript;
        std::optional<PersonalScripts::Prepared> personalScripts;
        std::optional<NativeLuaRuntime::Prepared> luaRuntime;
        size_t personalInvocations = 0;
        bool personalInvalid = false;
        std::vector<ReliablePersonalDialogue> dialogueOutputs;
        std::map<uint64_t, ActiveDialogue> activeDialogues;
        std::vector<std::pair<CellId, ActorVoiceCue>> voiceCues;
        std::map<PlayerId, JailServedCue> jailServed;
        std::map<PlayerId, std::vector<std::string>> notifications;
        std::map<PlayerId, PickpocketSessionCue> pickpocketSessions;
        std::map<PlayerId, uint8_t> forcedDrawStates;
        std::map<PlayerId, std::array<AllSkillSnapshot, ReplicatedAllSkillCount>> skillSnapshots;
        uint64_t target;
        bool contact;
        uint64_t beforeGeneration = 0;
        std::vector<uint8_t> constantReconciled;
        std::vector<uint8_t> passiveReconciled;
        uint64_t tick;
        std::array<float, 3> velocity;
        bool consumed = false;
        bool skippedTime = false;
        bool waitRestApplied() const noexcept override { return skippedTime; }
        std::optional<double> soloJailAdvanceHours() const noexcept override { return soloJailAdvanceHoursValue; }
        std::optional<double> soloJailAdvanceHoursValue;
        ServerApp::NativeTravelDiagnostics diagnostics;
        ActorTransaction(InventoryService& owner, std::unique_ptr<PreparedNativeInventory> input,
            std::unique_ptr<InteriorActorScene::Prepared> step, std::optional<MeleeAnimation> swing,
            uint64_t selected, bool contacted, std::optional<ActorCampaignCombat> stagedCombat,
            std::optional<ActorCampaignLife> stagedLife,
            std::vector<ActorCampaignLife> stagedNeighborLives,
            std::vector<ActorCampaignProjectile> stagedProjectiles,
            std::vector<ActorCampaignTimedEffect> stagedTimedEffects,
            std::optional<ActorCampaignCast> stagedCasting,
            std::unique_ptr<EquipmentRuntime::PreparedRespawn> stagedRespawn,
            std::unique_ptr<EquipmentRuntime::PreparedProjectileLoot> stagedLoot,
            std::vector<MeleeCombatEvent> stagedPlayerHits,
            std::vector<ActorMeleeCombatEvent> stagedActorHits,
            std::vector<MagicUseCombatEvent> stagedSpellCasts,
            std::vector<MagicImpactCue> stagedMagicImpactCues,
            std::vector<WeaponWear> stagedWear, std::vector<ItemCharge> stagedCharges, EquipmentBytes core,
            std::vector<std::pair<PlayerId, Transform>> stagedRelocations,
            uint64_t time, std::array<float,3> motion,
            ServerApp::NativeTravelDiagnostics report)
            : service(owner), command(std::move(input)), actor(std::move(step)), melee(std::move(swing)),
              combat(std::move(stagedCombat)), life(std::move(stagedLife)),
              neighborLives(std::move(stagedNeighborLives)),
              projectiles(std::move(stagedProjectiles)), timedEffects(std::move(stagedTimedEffects)), casting(stagedCasting),
              respawn(std::move(stagedRespawn)), loot(std::move(stagedLoot)),
              playerHits(std::move(stagedPlayerHits)),
              actorHits(std::move(stagedActorHits)), spellCasts(std::move(stagedSpellCasts)),
              magicImpactCues(std::move(stagedMagicImpactCues)),
              wear(std::move(stagedWear)), charges(std::move(stagedCharges)),
              relocations(std::move(stagedRelocations)),
              wornCore(std::move(core)), target(selected), contact(contacted), beforeGeneration(owner.mActorImageGeneration),
              tick(time), velocity(motion), diagnostics(report)
        { if (respawn) respawnCore.assign(respawn->image().begin(), respawn->image().end()); }
        bool changesInventory() const noexcept override
        { return bool(command) || !wear.empty() || !charges.empty() || bool(respawn) || bool(loot) || bool(membership); }
        bool changesDoorsOnly() const noexcept override
        { return bool(command) && command->changesDoorsOnly() && wear.empty() && charges.empty() && !respawn && !loot && !membership; }
        std::span<const CellId> changedDoorCells() const noexcept override
        { return command ? command->changedDoorCells() : std::span<const CellId>{}; }
        std::span<const DirtyDoorChange> changedDoors() const noexcept override
        { return command ? command->changedDoors() : std::span<const DirtyDoorChange>{}; }
        bool hasAmbientInventoryMutation() const noexcept override
        {
            return (command && command->hasAmbientInventoryMutation()) || !wear.empty() || !charges.empty()
                || bool(respawn) || bool(loot) || bool(membership)
                || (personalScripts && !personalScripts->itemTransfers.empty());
        }
        ActorSceneSnapshot snapshot() const
        {
            return actor && (!memberScene || memberScene->canInstall(*actor)) ? actor->snapshot()
                : (memberScene ? memberScene : service.mBinding.mNavigatingActor)->snapshot();
        }
        std::vector<ActorSceneSnapshot> neighborSnapshots() const
        {
            return actor && (!memberScene || memberScene->canInstall(*actor)) ? actor->neighborSnapshots()
                : (memberScene ? memberScene : service.mBinding.mNavigatingActor)->neighborSnapshots();
        }
        std::span<const std::pair<PlayerId, Transform>> playerRelocations() const override
        { return relocations; }
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        {
            if (consumed || personalInvalid || service.inventoryImage().empty() || beforeGeneration != service.mActorImageGeneration
                || (actor && !membership && !(memberScene ? memberScene : service.mBinding.mNavigatingActor)->canInstall(*actor))
                || (loot && loot->beforeRevision() != service.mWorld.getPtrRegistryRevision())
                || (respawn && respawn->revision() != service.mWorld.getPtrRegistryRevision() + 1))
                return CanonicalDurabilityResult::Rejected;
            try
            {
                for (const auto& change : wear)
                    if (!loot) if (const auto current = InventoryDetail::equippedCandidateCondition(
                            service.combatEquipmentValues(change.owner, command.get()), change.slot,
                            service.mRuntime.mStore); !current || current->item != change.before)
                        return CanonicalDurabilityResult::Rejected;
                for (const auto& charge : charges)
                {
                    const auto source = service.mWorld.getPtr(charge.item);
                    if (!source.hasLiveReference() || source.mContainerStore != &service.mRuntime.storage(charge.owner)
                        || source.getCellRef().getEnchantmentCharge() != charge.before
                        || (charge.consume && source.getCellRef().getCount() <= 0))
                        return CanonicalDurabilityResult::Rejected;
                }
                EquipmentBytes sealed;
                const auto compose = [&](std::span<const std::byte> inventory) {
                    // A prepared frame or replacement scene already owns the
                    // actor image; only the fallback needs the retained scene.
                    const auto retained = !actor && !memberScene
                        ? std::span<const char>(service.mLastSceneImage)
                        : std::span<const char>{};
                    const std::span<const char> candidate(reinterpret_cast<const char*>(inventory.data()), inventory.size());
                    if (!wornCore.empty()) wornInventory = service.replaceAreaCore(candidate, wornCore);
                    else if (respawn) wornInventory = service.replaceAreaCore(candidate, respawn->image());
                    const auto selected = !wornInventory.empty() ? std::span<const char>(wornInventory) : candidate;
                    const auto memberImage = memberScene ? memberScene->image() : EquipmentBytes{};
                    const auto frameImage = actor && (!memberScene || memberScene->canInstall(*actor))
                        ? actor->image() : memberScene ? std::span<const char>(memberImage) : retained;
                    sealed = service.sealActor(selected,
                        frameImage, tick, velocity, melee, target, contact, combat, life, neighborLives, projectiles,
                        timedEffects, casting, membership ? &membership->mDynamicActors : nullptr, membership.get(),
                        sharedScript ? std::span(sharedScript->image) : std::span<const char>{},
                        personalScripts ? std::span(personalScripts->image) : std::span<const char>{},
                        luaRuntime ? std::span(luaRuntime->image) : std::span<const char>{},
                        personalScripts ? &personalScripts->state : nullptr);
                    return persist(std::as_bytes(std::span(sealed)));
                };
                const auto result = command ? command->commit(compose) : compose(std::as_bytes(std::span(service.mImage)));
                if (result == CanonicalDurabilityResult::Rejected) return result;
                consumed = true;
                if (result == CanonicalDurabilityResult::Failed) service.mRuntime.mFailedClosed = true;
                else
                {
                    if (loot) service.mRuntime.installProjectileLoot(*loot);
                    else if (respawn) service.mRuntime.installRespawn(*respawn);
                    if (!loot && (!wear.empty() || !charges.empty()))
                    {
                        for (const auto& change : wear)
                            if (change.slot == MWWorld::InventoryStore::Slot_CarriedRight)
                                service.mRuntime.installWeaponWear(change.owner, change.before.mItem, change.condition,
                                    change.remainder);
                            else service.mRuntime.installArmorWear(change.owner, change.slot, change.before.mItem,
                                change.condition, change.remainder);
                        for (const auto& charge : charges)
                        {
                            if (charge.consume) service.mRuntime.installConsumedMagicItem(charge.owner, charge.item);
                            else service.mRuntime.installEnchantmentCharge(charge.owner, charge.item, charge.after);
                        }
                    }
                    if (respawn || !wear.empty() || !charges.empty() || loot)
                    {
                        if (wornCore.empty()) service.mCoreImage.swap(respawnCore);
                        else service.mCoreImage.swap(wornCore);
                        service.mImage.swap(wornInventory);
                    }
                    if (actor && (!memberScene || memberScene->canInstall(*actor)))
                    {
                        (memberScene ? memberScene : service.mBinding.mNavigatingActor)->install(*actor);
                        const auto img = actor->image();
                        service.mLastSceneImage.assign(img.begin(), img.end());
                    }
                    if (memberScene)
                    {
                        service.mBinding.mNavigatingActor->installActorSet(*memberScene);
                        service.mLastSceneImage = service.mBinding.mNavigatingActor->image();
                    }
                    if (membership)
                    {
                        for (size_t i = 0; i < service.playerCount(); ++i)
                            if (membership->mActors[i].mCharacterBody)
                            {
                                service.mRuntime.mCharacterBodies[i] = membership->mActors[i].mCharacterBody;
                                service.mRuntime.ownerPtr(i).get<ESM::NPC>()->mBase = service.mRuntime.mCharacterBodies[i].get();
                            }
                        service.mBinding = std::move(*membership);
                        service.mNeighborRespawnInventory.swap(memberBaselines);
                    }
                    service.mMelee = std::move(melee);
                    service.mMeleeTarget = target; service.mMeleeContacted = contact;
                    if (combat)
                        for (size_t index = 0; index < service.playerCount(); ++index)
                            if (combat->playerLives[index].generation != service.mCombat->playerLives[index].generation
                                || combat->playerLives[index].respawnTick != service.mCombat->playerLives[index].respawnTick)
                            {
                                for (auto& door : service.mAreaDoors) door.reports.erase(service.mBinding.mPlayers[index]);
                            }
                    service.mCombat = std::move(combat);
                    service.mLife = std::move(life);
                    service.mNeighborLives = std::move(neighborLives);
                    service.mProjectiles = std::move(projectiles);
                    service.mTimedEffects = std::move(timedEffects);
                    service.mNpcCast = casting;
                    service.mActorTick = tick; service.mActorVelocity = velocity;
                    if (sharedScript)
                    {
                        using std::swap;
                        swap(*service.mSharedScriptState, sharedScript->state);
                        service.mSharedScriptImage.swap(sharedScript->image);
                    }
                    if (personalScripts)
                    {
                        service.mPersonalScriptState->swap(personalScripts->state);
                        service.mPersonalScriptImage.swap(personalScripts->image);
                    }
                    service.mActiveDialogues = std::move(activeDialogues);
                    if (luaRuntime)
                    {
                        service.mBinding.mLuaRuntime->install(*luaRuntime);
                        service.mLuaRuntimeImage.swap(luaRuntime->image);
                    }
                    service.mActorImage.swap(sealed);
                    ++service.mActorImageGeneration;
                    const bool invMutated = (command && !command->changesDoorsOnly()) || !wear.empty()
                        || !charges.empty() || bool(respawn) || bool(loot) || bool(membership)
                        || (personalScripts && !personalScripts->itemTransfers.empty());
                    if (invMutated) service.mConstantReconciled.clear();
                    else if (!constantReconciled.empty()) service.mConstantReconciled.swap(constantReconciled);
                    if (membership) service.mPassiveReconciled.clear();
                    else if (!passiveReconciled.empty()) service.mPassiveReconciled.swap(passiveReconciled);
                    service.installActorPosition();
                    service.mTravelDiagnostics = diagnostics;
                }
                return result;
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Native actor commit failed: %.240s\n", error.what());
                service.mRuntime.mFailedClosed = true;
                return CanonicalDurabilityResult::Failed;
            }
            catch (...) { service.mRuntime.mFailedClosed = true; return CanonicalDurabilityResult::Failed; }
        }
    };

    class InventoryService::PlayerPhysicsTransaction final : public PreparedNativeInventory
    {
    public:
        InventoryService& service;
        std::unique_ptr<PreparedNativeInventory> native;
        std::shared_ptr<InteriorActorScene> scene;
        std::unique_ptr<InteriorActorScene::StagedPlayers> stagedPlayers;
        std::optional<ActorSceneWorld> candidateWorld;
        std::vector<std::unique_ptr<InteriorActorScene::Prepared>> steps;
        std::vector<PlayerPhysicsState> states;
        std::map<PlayerId, std::pair<uint64_t, uint64_t>> bindings;
        std::vector<NativePlayerMotion> motions;
        uint64_t beforeGeneration = 0;
        PlayerPhysicsTransaction(InventoryService& owner)
            : service(owner), steps(owner.playerCount()), states(owner.playerCount()),
              beforeGeneration(owner.mActorImageGeneration) {}
        bool changesInventory() const noexcept override { return native->changesInventory(); }
        bool changesDoorsOnly() const noexcept override { return native->changesDoorsOnly(); }
        std::span<const CellId> changedDoorCells() const noexcept override { return native->changedDoorCells(); }
        std::span<const DirtyDoorChange> changedDoors() const noexcept override { return native->changedDoors(); }
        bool hasAmbientInventoryMutation() const noexcept override { return native->hasAmbientInventoryMutation(); }
        bool waitRestApplied() const noexcept override { return native->waitRestApplied(); }
        std::optional<double> soloJailAdvanceHours() const noexcept override { return native->soloJailAdvanceHours(); }
        std::span<const NativePlayerMotion> playerMotions() const override { return motions; }
        std::span<const std::pair<PlayerId, Transform>> playerRelocations() const override
        { return native->playerRelocations(); }
        CanonicalDurabilityResult commit(const NativeInventoryCommit& persist) noexcept override
        {
            if (beforeGeneration != service.mActorImageGeneration || !native || !scene) return CanonicalDurabilityResult::Rejected;
            try
            {
                if (stagedPlayers)
                {
                    std::vector<std::pair<uint64_t, const InteriorActorScene::Prepared*>> stepPairs;
                    stepPairs.reserve(steps.size());
                    for (size_t i = 0; i < steps.size(); ++i)
                        if (steps[i]) stepPairs.emplace_back(PlayerHullBase + i, steps[i].get());
                    if (!scene->canInstallStagedPlayers(*stagedPlayers, stepPairs))
                        return CanonicalDurabilityResult::Rejected;
                }
                else
                {
                    for (size_t i = 0; i < steps.size(); ++i)
                        if (steps[i] && (!scene->hasPlayer(PlayerHullBase + i)
                                || !scene->forPlayer(PlayerHullBase + i).canInstall(*steps[i])))
                            return CanonicalDurabilityResult::Rejected;
                }
                EquipmentBytes sealed;
                const auto result = native->commit([&](std::span<const std::byte> image) {
                    const auto bytes = std::span(reinterpret_cast<const char*>(image.data()), image.size());
                    sealed = replaceSparseWorldPlayerPhysics(bytes, states);
                    const auto outcome = persist(std::as_bytes(std::span(sealed)));
                    if (outcome == CanonicalDurabilityResult::Committed)
                    {
                        if (stagedPlayers) scene->installStagedPlayers(*stagedPlayers);
                        if (candidateWorld) scene->replaceWorld(*candidateWorld);
                        for (size_t i = 0; i < steps.size(); ++i) if (steps[i])
                            scene->forPlayer(PlayerHullBase + i).install(*steps[i]);
                    }
                    return outcome;
                });
                if (result == CanonicalDurabilityResult::Committed)
                {
                    service.mPlayerFrames.swap(states);
                    service.mPlayerControlBindings = bindings;
                    service.mActorImage.swap(sealed);
                    ++service.mActorImageGeneration;
                }
                return result;
            }
            catch (...) { service.mRuntime.mFailedClosed = true; return CanonicalDurabilityResult::Failed; }
        }
    };


}

#endif
